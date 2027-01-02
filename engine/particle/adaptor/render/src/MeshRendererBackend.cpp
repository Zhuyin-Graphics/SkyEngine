#include "MeshRendererBackend.h"

#include "ParticleMeshPass.h"
#include "ParticleMeshPrimitives.h"
#include "ParticleRenderCommon.h"

#include <algorithm>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <particle/ParticleGpuLayout.h>
#include <span>

namespace sky::particle {
    aurora::FrameOperationResult
    MeshRendererBackend::Prepare(aurora::FrameFeaturePrepareContext &context, const aurora::ShaderResources &files, bool needReactive)
    {
        bool allPrimitivesReady = true;
        for (size_t i = 0u; i < primitives.size(); ++i) {
            if (static_cast<ParticleMeshPrimitive>(i) == ParticleMeshPrimitive::ASSET) {
                continue;
            }
            if (!primitives[i].buffer.IsValid()) {
                allPrimitivesReady = false;
                break;
            }
        }
        if (meshShader.IsValid() && (!needReactive || reactiveShader.IsValid()) && allPrimitivesReady) {
            return aurora::FrameOperationComplete{};
        }
        if (files.mode == aurora::ShaderResourceMode::DEVELOPMENT && !files.sources) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Particle mesh shader sources are unavailable"};
        }
        const auto info = context.GetRendererInfo();

        // Stage newly created shaders and primitive buffers so partial failures release everything cleanly.
        aurora::ShaderHandle                                                         newMeshShader;
        aurora::ShaderHandle                                                         newReactiveShader;
        std::array<PrimitiveBuffer, static_cast<size_t>(ParticleMeshPrimitive::END)> stagedPrimitives;
        const auto                                                                   cleanupStaged = [&]() {
            if (newMeshShader.IsValid()) {
                (void)context.DestroyShader(newMeshShader);
            }
            if (newReactiveShader.IsValid()) {
                (void)context.DestroyShader(newReactiveShader);
            }
            for (const auto &p : stagedPrimitives) {
                if (p.buffer.IsValid()) {
                    (void)context.DestroyPersistentBuffer(p.buffer);
                }
            }
        };

        aurora::ShaderTechnique technique;
        technique.vertex   = {.relativePath = "particle/ParticleMeshRender.slang", .entry = "VSMain"};
        technique.fragment = {.relativePath = "particle/ParticleMeshRender.slang", .entry = "FSMain"};

        if (!meshShader.IsValid()) {
            const auto compiled = aurora::CompileShaderTechnique(files, info.backend, technique);
            if (const auto *err = std::get_if<aurora::RendererError>(&compiled)) {
                cleanupStaged();
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, err->message};
            }
            const auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
            if (const auto *err = std::get_if<aurora::FrameError>(&created)) {
                cleanupStaged();
                return *err;
            }
            newMeshShader = std::get<aurora::ShaderHandle>(created);
        }

        if (needReactive && !reactiveShader.IsValid()) {
            technique.fragment.entry = "FSReactive";
            const auto compiled      = aurora::CompileShaderTechnique(files, info.backend, technique);
            if (const auto *err = std::get_if<aurora::RendererError>(&compiled)) {
                cleanupStaged();
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, err->message};
            }
            const auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
            if (const auto *err = std::get_if<aurora::FrameError>(&created)) {
                cleanupStaged();
                return *err;
            }
            newReactiveShader = std::get<aurora::ShaderHandle>(created);
        }

        for (size_t i = 0u; i < primitives.size(); ++i) {
            const auto prim = static_cast<ParticleMeshPrimitive>(i);
            if (prim == ParticleMeshPrimitive::ASSET || primitives[i].buffer.IsValid()) {
                continue;
            }
            auto &staged       = stagedPrimitives[i];
            staged.cpuVertices = BuildPrimitiveMeshVertices(prim);
            staged.vertexCount = static_cast<uint32_t>(staged.cpuVertices.size() / 2u);
            aurora::Buffer::Descriptor desc;
            desc.size    = static_cast<uint64_t>(staged.cpuVertices.size()) * sizeof(Vector4);
            desc.memory  = aurora::MemoryType::GPU_ONLY;
            desc.usage   = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_DST;
            auto created = context.CreatePersistentBuffer(desc);
            if (const auto *err = std::get_if<aurora::FrameError>(&created)) {
                cleanupStaged();
                return *err;
            }
            staged.buffer = std::get<aurora::BufferHandle>(created);
        }

        if (newMeshShader.IsValid()) {
            meshShader = newMeshShader;
        }
        if (newReactiveShader.IsValid()) {
            reactiveShader = newReactiveShader;
        }
        for (size_t i = 0u; i < primitives.size(); ++i) {
            if (stagedPrimitives[i].buffer.IsValid()) {
                primitives[i] = std::move(stagedPrimitives[i]);
            }
        }
        return aurora::FrameOperationComplete{};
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
        const uint64_t            frameSeq     = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;
        PrimitiveBuffer          *recordedSlot = nullptr;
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
            if (!slot.buffer.IsValid() || slot.vertexCount == 0u)
                return aurora::FrameOperationComplete{};
            const auto initState = slot.committed ? aurora::CopyBufferState::SHADER_READ : aurora::CopyBufferState::COMMON;
            const auto imp       = context.ImportBuffer(slot.buffer, initState, aurora::CopyBufferState::SHADER_READ, slot.committed);
            if (const auto *err = std::get_if<aurora::FrameError>(&imp))
                return *err;
            const auto handle = std::get<aurora::GraphBufferHandle>(imp);
            if (!slot.committed && slot.uploadRecordedSeq != frameSeq) {
                const auto up = context.Upload(std::as_bytes(std::span{slot.cpuVertices}), aurora::BufferUsageFlagBit::STORAGE);
                if (const auto *err = std::get_if<aurora::FrameError>(&up))
                    return *err;
                const auto &srcRange = std::get<aurora::RasterBufferRange>(up);
                if (const auto c = context.Copy(
                        aurora::BufferCopyPass{srcRange.buffer, handle, srcRange.offset, 0u, srcRange.size, true, "particle.mesh.upload"});
                    std::holds_alternative<aurora::FrameError>(c))
                    return c;
                recordedSlot = &slot;
            }
            meshVertRange = {handle, 0u, static_cast<uint64_t>(slot.cpuVertices.size()) * sizeof(Vector4)};
            vertexCount   = slot.vertexCount;
        }

        if (vertexCount == 0u)
            return aurora::FrameOperationComplete{};

        auto sceneToLogical = aurora::RenderIdentityMatrix();
        sceneToLogical.v[5] = -1.f;

        shared::ParticleMeshParams params{};
        params.viewProjection = target->logicalToClip * sceneToLogical * stage.view.view.projection * stage.view.view.view;
        params.emitterToWorld = binding.emitterToWorld;
        const auto viewInv    = stage.view.view.view.Inverse();
        params.cameraRight    = {viewInv.v[0], viewInv.v[1], viewInv.v[2], 0.f};
        params.cameraUp       = {viewInv.v[4], viewInv.v[5], viewInv.v[6], 0.f};
        params.cameraPosition = {viewInv.v[12], viewInv.v[13], viewInv.v[14], stage.view.view.projection.v[15] != 0.f ? 1.f : 0.f};

        const auto *bb             = aurora::BlackboardFromStageContext(stage);
        const auto  fog            = (bb && bb->medium) ? *bb->medium : aurora::SceneHeightFog{};
        const auto  mediumLighting = bb ? bb->mediumLighting : aurora::SceneMediumLightingResources{};
        params.medium              = {fog.extinction, fog.baseHeight, 1.f / fog.scaleHeight, fog.maxDistance};
        params.mediumColor         = {fog.color.x, fog.color.y, fog.color.z,
                              renderer.blend == ParticleBlendMode::ALPHA           ? 0.f
                                      : renderer.blend == ParticleBlendMode::PREMULTIPLIED ? 1.f
                                                                                           : 2.f};
        params.meshScaleEmissive   = meshCfg.scaleEmissive;
        params.meshFlags           = {binding.simSpace == ParticleSimSpace::LOCAL ? 1.f : 0.f, binding.useIndirection ? 1.f : 0.f, meshCfg.flags.y,
                            meshCfg.flags.z};
        params.lightDir            = {0.4f, 0.85f, 0.35f, 0.f};
        const float preExp         = bb ? bb->frameExposure.preExposure : stage.preExposure;
        const float invPreExp      = bb ? bb->frameExposure.invPreExposure : stage.invPreExposure;
        params.exposure            = {preExp, invPreExp, 0.f, 0.f};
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
        if (recordedSlot)
            recordedSlot->uploadRecordedSeq = frameSeq;
        colorPass.draws.push_back(std::move(draw));
        return aurora::FrameOperationComplete{};
    }

    void MeshRendererBackend::OnFrameCommitted(uint64_t sequence)
    {
        for (auto &p : primitives) {
            if (p.uploadRecordedSeq && *p.uploadRecordedSeq <= sequence) {
                p.committed = true;
                p.uploadRecordedSeq.reset();
            }
        }
    }

    void MeshRendererBackend::OnFrameDiscarded(uint64_t sequence)
    {
        for (auto &p : primitives) {
            if (p.uploadRecordedSeq && *p.uploadRecordedSeq == sequence) {
                p.uploadRecordedSeq.reset();
            }
        }
    }

    void MeshRendererBackend::OnRetired()
    {
        meshShader     = {};
        reactiveShader = {};
        meshSampler    = {};
        for (auto &p : primitives) {
            p.buffer = {};
            p.cpuVertices.clear();
            p.vertexCount = 0u;
            p.committed   = false;
            p.uploadRecordedSeq.reset();
        }
    }

} // namespace sky::particle
