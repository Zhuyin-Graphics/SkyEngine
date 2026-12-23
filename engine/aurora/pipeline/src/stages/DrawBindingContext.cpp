#include "stages/DrawBindingContext.h"

#include "GlobalBlock.h"
#include "InstanceBatch.h"
#include "SceneBatch.h"
#include "SceneSurfaceBatch.h"
#include "ShadowPass.h"
#include "SkinningBatch.h"
#include <algorithm>
#include <cmath>

namespace sky::aurora {
    namespace {
        FrameOperationResult BindSkinning(FrameGraphBuildContext                 &context,
                                          const ResolvedRasterDraw               &draw,
                                          PassResourceBindings                   &bindings,
                                          SceneTsaaRenderer::SkinningUploadCache &skinningCache)
        {
            const auto  slot      = shared::SkinningBatchBindings::gSkinningPalette;
            const auto &resources = draw.draw.shader->GetReflection().resources;
            const auto  declared =
                std::ranges::find_if(resources, [&](const auto &value) { return value.set == slot.set && value.binding == slot.binding; });
            if (bool(draw.skinning) != (declared != resources.end())) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Scene material skin input does not match its skeletal instance"};
            }
            if (!draw.skinning) {
                return FrameOperationComplete{};
            }
            if (const auto found = skinningCache.find(draw.skinning.get()); found != skinningCache.end()) {
                return bindings.Storage(slot, found->second);
            }
            auto uploaded = context.Upload(std::as_bytes(std::span{draw.skinning->matrices}), BufferUsageFlagBit::STORAGE);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            const auto range = std::get<RasterBufferRange>(uploaded);
            skinningCache.emplace(draw.skinning.get(), range);
            return bindings.Storage(slot, range);
        }

        FrameOperationResult BindInstances(FrameGraphBuildContext                 &context,
                                           const ResolvedRasterDraw               &draw,
                                           PassResourceBindings                   &bindings,
                                           SceneTsaaRenderer::InstanceUploadCache &instanceCache)
        {
            const auto  slot      = shared::InstanceBatchBindings::gInstanceTransforms;
            const auto &resources = draw.draw.shader->GetReflection().resources;
            const auto  declared =
                std::ranges::find_if(resources, [&](const auto &value) { return value.set == slot.set && value.binding == slot.binding; });
            if (bool(draw.instances) != (declared != resources.end())) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Scene material instance input does not match its instanced draw"};
            }
            if (!draw.instances) {
                return FrameOperationComplete{};
            }
            if (const auto found = instanceCache.find(draw.instances.get()); found != instanceCache.end()) {
                return bindings.Storage(slot, found->second);
            }
            auto uploaded = context.Upload(std::as_bytes(std::span{draw.instances->transforms}), BufferUsageFlagBit::STORAGE);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            const auto range = std::get<RasterBufferRange>(uploaded);
            instanceCache.emplace(draw.instances.get(), range);
            return bindings.Storage(slot, range);
        }

        const DrawBindingContext::PerDrawSet3Plan &
        ResolvePerDrawSet3Plan(const Shader &shader, bool allowSurface, std::vector<DrawBindingContext::PerDrawSet3Plan> &cache)
        {
            for (const auto &entry : cache) {
                if (entry.shader == &shader)
                    return entry;
            }
            DrawBindingContext::PerDrawSet3Plan plan;
            plan.shader          = &shader;
            plan.canFastPath     = shader.GetParameterTable().generation != 0;
            const auto &refl     = shader.GetReflection();
            const auto  baseType = [](ShaderResourceType t) {
                return t == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC ? ShaderResourceType::UNIFORM_BUFFER : t;
            };
            const auto matchesDecl = [&](const ShaderResource &actual, const ShaderResource &declared) {
                return baseType(actual.type) == baseType(declared.type) && actual.count == declared.count &&
                       actual.descriptorArray == declared.descriptorArray && actual.sampler == declared.sampler &&
                       actual.bufferKind == declared.bufferKind && actual.elementStride == declared.elementStride &&
                       actual.access == declared.access && IsRasterResourceSupported(actual);
            };
            const auto        &batchDecl    = shared::GetSceneBatchReflection().resources.front();
            const auto        &surfaceDecl  = shared::GetSceneSurfaceBatchReflection().resources.front();
            const auto        &instanceDecl = shared::GetInstanceBatchReflection().resources.front();
            const auto        &skinDecl     = shared::GetSkinningBatchReflection().resources.front();
            constexpr uint32_t kSet3        = shared::SceneBatchBindings::gSceneBatch.set;

            for (const auto &decl : refl.declarations) {
                if (decl.set != kSet3)
                    continue;
                const bool active = std::ranges::any_of(refl.resources, [&](const ShaderResource &res) {
                    return res.set == decl.set && res.binding == decl.binding && res.name == decl.name;
                });
                if (!active) {
                    plan.canFastPath = false;
                    break;
                }
            }
            if (plan.canFastPath) {
                static const uint64_t kBatchFp   = ShaderCpuSchemaFingerprint(shared::SceneBatchParams::Schema());
                static const uint64_t kSurfaceFp = ShaderCpuSchemaFingerprint(shared::SceneSurfaceParams::Schema());
                std::string           planError;
                for (const auto &res : refl.resources) {
                    if (res.set != kSet3)
                        continue;
                    if (res.binding == shared::SceneBatchBindings::gSceneBatch.binding && matchesDecl(res, batchDecl)) {
                        plan.hasBatch  = true;
                        plan.batchType = res.type;
                        plan.batchPlan = shader.GetUniformPlan(kSet3, res.binding, shared::SceneBatchParams::Schema(), kBatchFp, planError);
                        if (!plan.batchPlan) {
                            plan.canFastPath = false;
                            break;
                        }
                    } else if (allowSurface && res.binding == shared::SceneSurfaceBatchBindings::gSceneSurface.binding &&
                               matchesDecl(res, surfaceDecl)) {
                        plan.hasSurface  = true;
                        plan.surfaceType = res.type;
                        plan.surfacePlan =
                            shader.GetUniformPlan(kSet3, res.binding, shared::SceneSurfaceParams::Schema(), kSurfaceFp, planError);
                        if (!plan.surfacePlan) {
                            plan.canFastPath = false;
                            break;
                        }
                    } else if (res.binding == shared::InstanceBatchBindings::gInstanceTransforms.binding && matchesDecl(res, instanceDecl)) {
                        plan.hasInstances = true;
                    } else if (res.binding == shared::SkinningBatchBindings::gSkinningPalette.binding && matchesDecl(res, skinDecl)) {
                        plan.hasSkinning = true;
                    } else {
                        plan.canFastPath = false;
                        break;
                    }
                }
            }
            cache.push_back(std::move(plan));
            return cache.back();
        }

        FrameOperationResult ResolvePerDrawSet3Fast(FrameGraphBuildContext                    &context,
                                                    const ResolvedRasterDraw                  &resolvedDraw,
                                                    const DrawBindingContext::PerDrawSet3Plan &plan,
                                                    SceneTsaaRenderer::SkinningUploadCache    &skinningCache,
                                                    SceneTsaaRenderer::InstanceUploadCache    &instanceCache,
                                                    std::vector<std::byte>                    &encodeScratch,
                                                    FrameBindingGroupUse                      &outSet3,
                                                    const char                                *errorPrefix)
        {
            if (bool(resolvedDraw.skinning) != plan.hasSkinning) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Scene material skin input does not match its skeletal instance"};
            }
            if (bool(resolvedDraw.instances) != plan.hasInstances) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Scene material instance input does not match its instanced draw"};
            }
            constexpr uint32_t kSet3 = shared::SceneBatchBindings::gSceneBatch.set;
            RasterBindingDraft draft;
            if (plan.hasBatch) {
                const shared::SceneBatchParams batch{.world = resolvedDraw.world};
                const auto                     raw = std::as_bytes(std::span{&batch, 1});
                std::span<const std::byte>     payload;
                if (plan.batchPlan->wholeCopy) {
                    payload = raw;
                } else {
                    std::string encodeError;
                    if (!EncodeShaderUniform(*plan.batchPlan, raw, encodeScratch, encodeError)) {
                        return FrameError{.code    = FrameErrorCode::INVALID_ARGUMENT,
                                          .message = errorPrefix ? std::string(errorPrefix) + encodeError : encodeError};
                    }
                    payload = encodeScratch;
                }
                auto written = context.WriteUniform(kSet3, shared::SceneBatchBindings::gSceneBatch.binding, payload, plan.batchType);
                if (const auto *error = std::get_if<FrameError>(&written)) {
                    return errorPrefix ? FrameError{.code = error->code, .message = std::string(errorPrefix) + error->message} : *error;
                }
                draft.uniforms.push_back(std::get<RasterUniformBinding>(written));
            }
            if (plan.hasSurface) {
                const shared::SceneSurfaceParams surfaceParams{{static_cast<float>(resolvedDraw.receiveShadow), 0, 0, 0}};
                const auto                       raw = std::as_bytes(std::span{&surfaceParams, 1});
                std::span<const std::byte>       payload;
                if (plan.surfacePlan->wholeCopy) {
                    payload = raw;
                } else {
                    std::string encodeError;
                    if (!EncodeShaderUniform(*plan.surfacePlan, raw, encodeScratch, encodeError)) {
                        return FrameError{.code    = FrameErrorCode::INVALID_ARGUMENT,
                                          .message = errorPrefix ? std::string(errorPrefix) + encodeError : encodeError};
                    }
                    payload = encodeScratch;
                }
                auto written = context.WriteUniform(kSet3, shared::SceneSurfaceBatchBindings::gSceneSurface.binding, payload, plan.surfaceType);
                if (const auto *error = std::get_if<FrameError>(&written)) {
                    return errorPrefix ? FrameError{.code = error->code, .message = std::string(errorPrefix) + error->message} : *error;
                }
                draft.uniforms.push_back(std::get<RasterUniformBinding>(written));
            }
            if (plan.hasSkinning) {
                RasterBufferRange range;
                if (const auto found = skinningCache.find(resolvedDraw.skinning.get()); found != skinningCache.end()) {
                    range = found->second;
                } else {
                    auto uploaded = context.Upload(std::as_bytes(std::span{resolvedDraw.skinning->matrices}), BufferUsageFlagBit::STORAGE);
                    if (const auto *error = std::get_if<FrameError>(&uploaded))
                        return *error;
                    range = std::get<RasterBufferRange>(uploaded);
                    skinningCache.emplace(resolvedDraw.skinning.get(), range);
                }
                draft.storage.push_back({kSet3, shared::SkinningBatchBindings::gSkinningPalette.binding, range, 0});
            }
            if (plan.hasInstances) {
                RasterBufferRange range;
                if (const auto found = instanceCache.find(resolvedDraw.instances.get()); found != instanceCache.end()) {
                    range = found->second;
                } else {
                    auto uploaded = context.Upload(std::as_bytes(std::span{resolvedDraw.instances->transforms}), BufferUsageFlagBit::STORAGE);
                    if (const auto *error = std::get_if<FrameError>(&uploaded))
                        return *error;
                    range = std::get<RasterBufferRange>(uploaded);
                    instanceCache.emplace(resolvedDraw.instances.get(), range);
                }
                draft.storage.push_back({kSet3, shared::InstanceBatchBindings::gInstanceTransforms.binding, range, 0});
            }
            if (draft.uniforms.empty() && draft.storage.empty()) {
                outSet3 = {};
                return FrameOperationComplete{};
            }
            auto interned = context.InternBindingGroup(resolvedDraw.draw.shader, kSet3, std::move(draft));
            if (const auto *error = std::get_if<FrameError>(&interned)) {
                return errorPrefix ? FrameError{.code = error->code, .message = std::string(errorPrefix) + error->message} : *error;
            }
            outSet3 = std::move(std::get<FrameBindingGroupUse>(interned));
            return FrameOperationComplete{};
        }

        std::variant<FrameError, FrameBindingGroupUse>
        ResolveHoistedMaterialSet(FrameGraphBuildContext                               &context,
                                  const ResolvedRasterDraw                             &resolvedDraw,
                                  SceneMaterialReflectionCache                         &materialSchemaCache,
                                  std::vector<DrawBindingContext::HoistedMaterialSet>  &hoistedMaterials,
                                  const char                                           *errorPrefix)
        {
            const auto *shader = resolvedDraw.draw.shader.Get();
            const bool  cacheable =
                static_cast<bool>(resolvedDraw.materialResource.product) && resolvedDraw.materialResource.revision != 0u;
            if (cacheable) {
                const auto it = std::find_if(hoistedMaterials.begin(), hoistedMaterials.end(), [&](const auto &entry) {
                    return entry.shader == shader && entry.materialResource == resolvedDraw.materialResource;
                });
                if (it != hoistedMaterials.end()) {
                    return it->set2;
                }
            }
            const auto materialSchema = SceneMaterialSchemaRef(*resolvedDraw.draw.shader, resolvedDraw.material, materialSchemaCache);
            if (const auto *error = std::get_if<FrameError>(&materialSchema))
                return *error;
            PassResourceBindings material(*std::get<const ShaderReflection *>(materialSchema));
            if (const auto result = BindSceneMaterial(context, resolvedDraw.material, material); const auto *error = std::get_if<FrameError>(&result)) {
                return *error;
            }
            constexpr uint32_t          kMaterialSetMask = 1u << 2;
            const PassResourceBindings *materialGroups[]{&material};
            FrameBindingGroups          groups{};
            if (const auto result = PassResourceBindings::ApplySets(context, resolvedDraw.draw.shader, kMaterialSetMask, materialGroups, groups);
                const auto *error = std::get_if<FrameError>(&result)) {
                return errorPrefix ? FrameError{.code = error->code, .message = std::string(errorPrefix) + error->message} : *error;
            }
            if (cacheable) {
                hoistedMaterials.push_back({shader, resolvedDraw.materialResource, groups[2]});
            }
            return groups[2];
        }

        FrameOperationResult BindPerDrawSets(FrameGraphBuildContext                            &context,
                                             ResolvedRasterDraw                                &resolvedDraw,
                                             const FrameBindingGroupUse                        &set0,
                                             const FrameBindingGroupUse                        &set1,
                                             const FrameBindingGroupUse                        &set2,
                                             SceneTsaaRenderer::SkinningUploadCache            &skinningCache,
                                             SceneTsaaRenderer::InstanceUploadCache            &instanceCache,
                                             std::vector<DrawBindingContext::PerDrawSet3Plan>  &set3Plans,
                                             std::vector<std::byte>                            &encodeScratch,
                                             const char                                        *errorPrefix)
        {
            auto       &draw = resolvedDraw.draw;
            const auto &plan = ResolvePerDrawSet3Plan(*draw.shader, true, set3Plans);
            if (plan.canFastPath) {
                draw.groups[0] = set0;
                draw.groups[1] = set1;
                draw.groups[2] = set2;
                return ResolvePerDrawSet3Fast(context, resolvedDraw, plan, skinningCache, instanceCache, encodeScratch, draw.groups[3],
                                              errorPrefix);
            }
            const auto &reflection = draw.shader->GetReflection();
            const auto  find       = [&](auto slot) {
                return std::find_if(reflection.resources.begin(), reflection.resources.end(),
                                    [&](const auto &resource) { return resource.set == slot.set && resource.binding == slot.binding; });
            };
            const shared::SceneBatchParams batch{.world = resolvedDraw.world};
            const auto                     batchResource = find(shared::SceneBatchBindings::gSceneBatch);
            PassResourceBindings           batchBindings(shared::GetSceneBatchReflection());
            if (batchResource != reflection.resources.end()) {
                if (const auto result = batchBindings.UniformData(shared::SceneBatchBindings::gSceneBatch, batch, batchResource->type);
                    std::holds_alternative<FrameError>(result)) {
                    return result;
                }
            }
            PassResourceBindings surface(shared::GetSceneSurfaceBatchReflection());
            const auto           surfaceResource = find(shared::SceneSurfaceBatchBindings::gSceneSurface);
            if (surfaceResource != reflection.resources.end()) {
                const shared::SceneSurfaceParams surfaceParams{{static_cast<float>(resolvedDraw.receiveShadow), 0, 0, 0}};
                if (const auto result = surface.UniformData(shared::SceneSurfaceBatchBindings::gSceneSurface, surfaceParams, surfaceResource->type);
                    std::holds_alternative<FrameError>(result)) {
                    return result;
                }
            }
            PassResourceBindings skinning(shared::GetSkinningBatchReflection());
            if (const auto result = BindSkinning(context, resolvedDraw, skinning, skinningCache); std::holds_alternative<FrameError>(result)) {
                return result;
            }
            PassResourceBindings instances(shared::GetInstanceBatchReflection());
            if (const auto result = BindInstances(context, resolvedDraw, instances, instanceCache); std::holds_alternative<FrameError>(result)) {
                return result;
            }
            draw.groups[0] = set0;
            draw.groups[1] = set1;
            draw.groups[2] = set2;
            constexpr uint32_t          kPerDrawSetMask = 1u << 3;
            const PassResourceBindings *perDrawGroups[]{&batchBindings, &surface, &skinning, &instances};
            if (const auto result = PassResourceBindings::ApplySets(context, draw.shader, kPerDrawSetMask, perDrawGroups, draw.groups);
                const auto *error = std::get_if<FrameError>(&result)) {
                return FrameError{.code = error->code, .message = std::string(errorPrefix) + error->message};
            }
            return FrameOperationComplete{};
        }
    } // namespace

    void DrawBindingContext::BeginView(DeviceFrameLease lease, uint64_t graphId)
    {
        if (cacheLease != lease || cacheGraph != graphId) {
            skinningCache.clear();
            instanceCache.clear();
            cacheLease = lease;
            cacheGraph = graphId;
        }
    }

    void DrawBindingContext::ClearPerFrameCaches()
    {
        skinningCache.clear();
        instanceCache.clear();
        cacheGraph = 0;
    }

    void DrawBindingContext::Reset()
    {
        ClearPerFrameCaches();
        cacheLease = {};
        materialSchemaCache.Clear();
        pointClampSampler.Reset(nullptr);
    }

    bool DrawBindingContext::ShaderDeclaresSlot(const Shader &shader, uint32_t set, uint32_t binding) noexcept
    {
        const auto &resources = shader.GetReflection().resources;
        return std::ranges::any_of(resources, [set, binding](const auto &res) { return res.set == set && res.binding == binding; });
    }

    bool DrawBindingContext::AnyDrawUsesSlot(std::span<const ResolvedRasterDraw> draws, uint32_t set, uint32_t binding) noexcept
    {
        return std::ranges::any_of(draws, [set, binding](const ResolvedRasterDraw &draw) {
            return ShaderDeclaresSlot(*draw.draw.shader, set, binding);
        });
    }

    void DrawBindingContext::OrientDepthForReverseZ(std::vector<RasterDraw> &draws, bool reverseDepth) noexcept
    {
        if (!reverseDepth) {
            return;
        }
        for (auto &draw : draws) {
            switch (draw.depth.compare) {
            case CompareOp::LESS: draw.depth.compare = CompareOp::GREATER; break;
            case CompareOp::LESS_OR_EQUAL: draw.depth.compare = CompareOp::GREATER_OR_EQUAL; break;
            case CompareOp::GREATER: draw.depth.compare = CompareOp::LESS; break;
            case CompareOp::GREATER_OR_EQUAL: draw.depth.compare = CompareOp::LESS_OR_EQUAL; break;
            default: break;
            }
        }
    }

    FrameOperationResult DrawBindingContext::BindGlobal(FrameGraphBuildContext &context, PassResourceBindings &bindings, bool needsPointSampler)
    {
        const auto                &frame = *context.GetInputs().prepared;
        const shared::GlobalParams params{{static_cast<float>(frame.timeSeconds), frame.deltaSeconds, 0, 0}};
        if (!std::isfinite(params.frameTime.x) || !std::isfinite(params.frameTime.y)) {
            return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = "Frame time exceeds shader float range"};
        }
        if (const auto result = bindings.UniformData(shared::GlobalBlockBindings::gGlobal, params); std::holds_alternative<FrameError>(result))
            return result;
        if (needsPointSampler) {
            if (!pointClampSampler) {
                Sampler::Descriptor desc;
                desc.minFilter    = desc.magFilter = Filter::NEAREST;
                desc.mipmapMode   = MipFilter::NEAREST;
                desc.addressModeU = desc.addressModeV = desc.addressModeW = WrapMode::CLAMP_TO_EDGE;
                const auto created                                        = context.CreateSampler(desc);
                if (const auto *error = std::get_if<FrameError>(&created))
                    return *error;
                pointClampSampler = std::get<SamplerPtr>(created);
            }
            return bindings.Sampler(shared::GlobalBlockBindings::gPointClampSampler, pointClampSampler);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindOpaqueDraws(FrameGraphBuildContext         &context,
                                                             const shared::OpaquePassParams &params,
                                                             std::span<ResolvedRasterDraw>   draws,
                                                             const PassResourceBindings     &lighting,
                                                             const PassResourceBindings     &environment,
                                                             const PassResourceBindings     &gi,
                                                             std::vector<RasterDraw>        &boundDraws)
    {
        struct PassBindings {
            PassResourceBindings bindings{shared::GetOpaquePassReflection()};
            bool                 ready = false;
        };
        struct HoistedPassSets {
            const Shader        *shader = nullptr;
            FrameBindingGroupUse set0, set1;
        };
        std::array<PassBindings, 2>     passes;
        std::vector<HoistedPassSets>    hoistedSets;
        std::vector<HoistedMaterialSet> hoistedMaterials;
        std::vector<PerDrawSet3Plan>    set3Plans;
        std::vector<std::byte>          encodeScratch;
        PassResourceBindings            global(shared::GetGlobalBlockReflection());
        const bool                      needsPointSampler = AnyDrawUsesSlot(
            draws, shared::GlobalBlockBindings::gPointClampSampler.set, shared::GlobalBlockBindings::gPointClampSampler.binding);
        if (const auto result = BindGlobal(context, global, needsPointSampler); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        boundDraws.reserve(boundDraws.size() + draws.size());
        constexpr uint32_t kInvariantSetMask = (1u << 0) | (1u << 1);
        for (auto &resolvedDraw : draws) {
            const auto &reflection = resolvedDraw.draw.shader->GetReflection();
            const auto  find       = [&](auto slot) {
                return std::find_if(reflection.resources.begin(), reflection.resources.end(),
                                    [&](const auto &resource) { return resource.set == slot.set && resource.binding == slot.binding; });
            };
            auto hoistedIt = std::ranges::find(hoistedSets, resolvedDraw.draw.shader.Get(), &HoistedPassSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                const auto passResource = find(shared::OpaquePassBindings::gOpaquePass);
                const auto passIndex    = static_cast<size_t>(passResource != reflection.resources.end() &&
                                                           passResource->type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC);
                auto      &passBindings = passes[passIndex].bindings;
                auto      &ready        = passes[passIndex].ready;
                if (passResource != reflection.resources.end() && !ready) {
                    const auto result = passBindings.UniformData(shared::OpaquePassBindings::gOpaquePass, params, passResource->type);
                    if (std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                    ready = true;
                }
                const PassResourceBindings *invariantGroups[]{&global, &passBindings, &lighting, &environment, &gi};
                FrameBindingGroups          groups{};
                if (const auto result = PassResourceBindings::ApplySets(context, resolvedDraw.draw.shader, kInvariantSetMask, invariantGroups, groups);
                    const auto *error = std::get_if<FrameError>(&result)) {
                    return FrameError{.code = error->code, .message = "Shader does not match the scene pass declarations: " + error->message};
                }
                hoistedSets.push_back({resolvedDraw.draw.shader.Get(), std::move(groups[0]), std::move(groups[1])});
                hoistedIt = hoistedSets.end() - 1;
            }
            const auto set2 = ResolveHoistedMaterialSet(context, resolvedDraw, materialSchemaCache, hoistedMaterials,
                                                        "Shader does not match the scene pass declarations: ");
            if (const auto *error = std::get_if<FrameError>(&set2)) {
                return *error;
            }
            if (const auto result = BindPerDrawSets(context, resolvedDraw, hoistedIt->set0, hoistedIt->set1,
                                                    std::get<FrameBindingGroupUse>(set2), skinningCache, instanceCache, set3Plans,
                                                    encodeScratch, "Shader does not match the scene pass declarations: ");
                std::holds_alternative<FrameError>(result)) {
                return result;
            }
            boundDraws.push_back(std::move(resolvedDraw.draw));
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindTransparentDraws(FrameGraphBuildContext              &context,
                                                                  const shared::TransparentPassParams &transparentParams,
                                                                  const shared::OpaquePassParams      &opaqueParams,
                                                                  std::span<ResolvedRasterDraw>        draws,
                                                                  GraphImageHandle                     sceneColor,
                                                                  GraphImageHandle                     sceneDepth,
                                                                  const SamplerPtr                    &colorSampler,
                                                                  const PassResourceBindings          &lighting,
                                                                  const PassResourceBindings          &environment,
                                                                  const PassResourceBindings          &gi,
                                                                  std::vector<RasterDraw>             &boundDraws)
    {
        struct HoistedPassSets {
            const Shader        *shader = nullptr;
            FrameBindingGroupUse set0, set1;
        };
        std::vector<HoistedPassSets>    hoistedSets;
        std::vector<HoistedMaterialSet> hoistedMaterials;
        std::vector<PerDrawSet3Plan>    set3Plans;
        std::vector<std::byte>          encodeScratch;
        PassResourceBindings            global(shared::GetGlobalBlockReflection());
        const bool                      needsPointSampler = AnyDrawUsesSlot(
            draws, shared::GlobalBlockBindings::gPointClampSampler.set, shared::GlobalBlockBindings::gPointClampSampler.binding);
        if (const auto result = BindGlobal(context, global, needsPointSampler); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        boundDraws.reserve(boundDraws.size() + draws.size());
        constexpr uint32_t kInvariantSetMask = (1u << 0) | (1u << 1);

        for (auto &resolvedDraw : draws) {
            const auto &reflection = resolvedDraw.draw.shader->GetReflection();
            const auto  find       = [&](auto slot) {
                return std::find_if(reflection.resources.begin(), reflection.resources.end(),
                                    [&](const auto &resource) { return resource.set == slot.set && resource.binding == slot.binding; });
            };
            auto hoistedIt = std::ranges::find(hoistedSets, resolvedDraw.draw.shader.Get(), &HoistedPassSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                PassResourceBindings passBindings(shared::GetTransparentPassReflection());
                PassResourceBindings opaqueFallback(shared::GetOpaquePassReflection());
                const auto           slot0 = find(shared::TransparentPassBindings::gTransparentPass);
                const bool           usesOpaqueSlot0 =
                    slot0 != reflection.resources.end() && slot0->name == shared::GetOpaquePassReflection().resources.front().name;
                if (slot0 != reflection.resources.end()) {
                    if (usesOpaqueSlot0) {
                        if (const auto result = opaqueFallback.UniformData(shared::OpaquePassBindings::gOpaquePass, opaqueParams, slot0->type);
                            std::holds_alternative<FrameError>(result))
                            return result;
                    } else {
                        if (const auto result =
                                passBindings.UniformData(shared::TransparentPassBindings::gTransparentPass, transparentParams, slot0->type);
                            std::holds_alternative<FrameError>(result))
                            return result;
                    }
                }
                if (sceneColor.graph != 0 && find(shared::TransparentPassBindings::gSceneColor) != reflection.resources.end()) {
                    if (const auto result = passBindings.Image(shared::TransparentPassBindings::gSceneColor, sceneColor);
                        std::holds_alternative<FrameError>(result))
                        return result;
                }
                if (sceneDepth.graph != 0 && find(shared::TransparentPassBindings::gSceneDepth) != reflection.resources.end()) {
                    if (const auto result = passBindings.Image(shared::TransparentPassBindings::gSceneDepth, sceneDepth);
                        std::holds_alternative<FrameError>(result))
                        return result;
                }
                if (find(shared::TransparentPassBindings::gSceneColorSampler) != reflection.resources.end()) {
                    if (const auto result = passBindings.Sampler(shared::TransparentPassBindings::gSceneColorSampler, colorSampler);
                        std::holds_alternative<FrameError>(result))
                        return result;
                }
                const PassResourceBindings *passGroup = usesOpaqueSlot0 ? &opaqueFallback : &passBindings;
                const PassResourceBindings *invariantGroups[]{&global, passGroup, &lighting, &environment, &gi};
                FrameBindingGroups          groups{};
                if (const auto result = PassResourceBindings::ApplySets(context, resolvedDraw.draw.shader, kInvariantSetMask, invariantGroups, groups);
                    const auto *error = std::get_if<FrameError>(&result)) {
                    return FrameError{.code = error->code, .message = "Transparent shader does not match pass declarations: " + error->message};
                }
                hoistedSets.push_back({resolvedDraw.draw.shader.Get(), std::move(groups[0]), std::move(groups[1])});
                hoistedIt = hoistedSets.end() - 1;
            }
            const auto set2 = ResolveHoistedMaterialSet(context, resolvedDraw, materialSchemaCache, hoistedMaterials,
                                                        "Transparent shader does not match draw declarations: ");
            if (const auto *error = std::get_if<FrameError>(&set2)) {
                return *error;
            }
            if (const auto result = BindPerDrawSets(context, resolvedDraw, hoistedIt->set0, hoistedIt->set1,
                                                    std::get<FrameBindingGroupUse>(set2), skinningCache, instanceCache, set3Plans,
                                                    encodeScratch, "Transparent shader does not match draw declarations: ");
                std::holds_alternative<FrameError>(result)) {
                return result;
            }
            boundDraws.push_back(std::move(resolvedDraw.draw));
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindShadowDraws(FrameGraphBuildContext             &context,
                                                             std::span<const ResolvedRasterDraw> casters,
                                                             const Matrix4                      &projection,
                                                             bool                                enableDepthPancaking,
                                                             std::vector<RasterDraw>            &draws)
    {
        std::vector<uint32_t> indices(casters.size());
        for (uint32_t i = 0; i < static_cast<uint32_t>(casters.size()); ++i)
            indices[i] = i;
        std::vector<HoistedMaterialSet>     hoistedMaterials;
        std::vector<PerDrawSet3Plan>        set3Plans;
        std::vector<CachedShadowCasterSets> cachedCasterSets(casters.size());
        std::vector<std::byte>              encodeScratch;
        return BindShadowDraws(context, casters, indices, projection, enableDepthPancaking, hoistedMaterials, set3Plans, cachedCasterSets,
                               encodeScratch, draws);
    }

    FrameOperationResult DrawBindingContext::BindShadowDraws(FrameGraphBuildContext              &context,
                                                             std::span<const ResolvedRasterDraw>  baseCasters,
                                                             std::span<const uint32_t>            casterIndices,
                                                             const Matrix4                       &projection,
                                                             bool                                 enableDepthPancaking,
                                                             std::vector<HoistedMaterialSet>     &hoistedMaterials,
                                                             std::vector<PerDrawSet3Plan>        &set3Plans,
                                                             std::vector<CachedShadowCasterSets> &cachedCasterSets,
                                                             std::vector<std::byte>              &encodeScratch,
                                                             std::vector<RasterDraw>             &draws)
    {
        struct HoistedPassSets {
            const Shader        *shader = nullptr;
            FrameBindingGroupUse set0, set1;
        };
        std::vector<HoistedPassSets> hoistedSets;
        PassResourceBindings         pass(shared::GetShadowPassReflection());
        PassResourceBindings         global(shared::GetGlobalBlockReflection());
        const bool                   needsPointSampler = std::ranges::any_of(casterIndices, [&](uint32_t idx) {
            return ShaderDeclaresSlot(*baseCasters[idx].draw.shader, shared::GlobalBlockBindings::gPointClampSampler.set,
                                      shared::GlobalBlockBindings::gPointClampSampler.binding);
        });
        if (const auto result = BindGlobal(context, global, needsPointSampler); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        const shared::ShadowPassParams shadowParams{
            .lightViewProjection = projection,
            .shadowDepthParams   = {enableDepthPancaking ? 1.f : 0.f, 0.f, 0.f, 0.f},
        };
        if (const auto written = pass.UniformData(shared::ShadowPassBindings::gShadowPass, shadowParams); std::holds_alternative<FrameError>(written)) {
            return written;
        }
        constexpr uint32_t          kInvariantSetMask = (1u << 0) | (1u << 1);
        constexpr uint32_t          kPerDrawSetMask   = 1u << 3;
        const PassResourceBindings *invariantGroups[]{&global, &pass};
        draws.reserve(draws.size() + casterIndices.size());
        for (const uint32_t idx : casterIndices) {
            const auto &caster    = baseCasters[idx];
            auto        draw      = caster.draw;
            auto        hoistedIt = std::ranges::find(hoistedSets, draw.shader.Get(), &HoistedPassSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                FrameBindingGroups groups{};
                if (const auto applied = PassResourceBindings::ApplySets(context, draw.shader, kInvariantSetMask, invariantGroups, groups);
                    std::holds_alternative<FrameError>(applied)) {
                    return applied;
                }
                hoistedSets.push_back({draw.shader.Get(), std::move(groups[0]), std::move(groups[1])});
                hoistedIt = hoistedSets.end() - 1;
            }
            auto &cachedSets = cachedCasterSets[idx];
            if (!cachedSets.ready) {
                const auto set2 = ResolveHoistedMaterialSet(context, caster, materialSchemaCache, hoistedMaterials, nullptr);
                if (const auto *error = std::get_if<FrameError>(&set2)) {
                    return *error;
                }
                cachedSets.set2  = std::get<FrameBindingGroupUse>(set2);
                const auto &plan = ResolvePerDrawSet3Plan(*draw.shader, false, set3Plans);
                if (plan.canFastPath) {
                    if (const auto result = ResolvePerDrawSet3Fast(context, caster, plan, skinningCache, instanceCache, encodeScratch,
                                                                   cachedSets.set3, nullptr);
                        std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                } else {
                    PassResourceBindings batch(shared::GetSceneBatchReflection());
                    if (const auto result =
                            batch.UniformData(shared::SceneBatchBindings::gSceneBatch, shared::SceneBatchParams{.world = caster.world});
                        std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                    PassResourceBindings skinning(shared::GetSkinningBatchReflection());
                    if (const auto result = BindSkinning(context, caster, skinning, skinningCache); std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                    PassResourceBindings instances(shared::GetInstanceBatchReflection());
                    if (const auto result = BindInstances(context, caster, instances, instanceCache); std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                    FrameBindingGroups          set3Groups{};
                    const PassResourceBindings *perDrawGroups[]{&batch, &skinning, &instances};
                    if (const auto applied = PassResourceBindings::ApplySets(context, draw.shader, kPerDrawSetMask, perDrawGroups, set3Groups);
                        std::holds_alternative<FrameError>(applied)) {
                        return applied;
                    }
                    cachedSets.set3 = std::move(set3Groups[3]);
                }
                cachedSets.ready = true;
            }
            draw.groups[0] = hoistedIt->set0;
            draw.groups[1] = hoistedIt->set1;
            draw.groups[2] = cachedSets.set2;
            draw.groups[3] = cachedSets.set3;
            draws.push_back(std::move(draw));
        }
        return FrameOperationComplete{};
    }

} // namespace sky::aurora
