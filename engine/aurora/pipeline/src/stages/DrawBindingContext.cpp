#include "stages/DrawBindingContext.h"

#include "GlobalBlock.h"
#include "InstanceBatch.h"
#include "ShadowPass.h"
#include "SkinningBatch.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace sky::aurora {
    namespace {
        Vector4 BoundsToCenterRadius(const std::optional<AABB> &bounds, const Matrix4 &world) noexcept
        {
            if (!bounds) {
                return Vector4{world.v[12], world.v[13], world.v[14], 0.f};
            }
            const Vector3 center = (bounds->min + bounds->max) * 0.5f;
            const Vector3 ext    = (bounds->max - bounds->min) * 0.5f;
            const float   radius = std::sqrt(ext.x * ext.x + ext.y * ext.y + ext.z * ext.z);
            return Vector4{center.x, center.y, center.z, std::isfinite(radius) ? radius : 0.f};
        }

        uint32_t BuildDrawPushFlags(const PipelineSceneDraw &src, bool motionValid) noexcept
        {
            uint32_t flags = 0u;
            if ((src.item.drawFlags & PREPARED_DRAW_RECEIVE_SHADOW) != 0u) {
                flags |= kDrawPushFlagReceiveShadow;
            }
            if (motionValid) {
                flags |= kDrawPushFlagMotionValid;
            }
            if (src.skinning) {
                flags |= kDrawPushFlagSkinned;
            }
            if (src.instances) {
                flags |= kDrawPushFlagInstanced;
            }
            return flags;
        }
    } // namespace

    void DrawBindingContext::BeginView(BackendFrameSlot slot, uint64_t graphId)
    {
        materialCache.BeginFrame(graphId);
        if (cacheSlot != slot || cacheGraph != graphId) {
            cacheSlot  = slot;
            cacheGraph = graphId;
        }
        batchUploader.BeginFrame(graphId);
        viewBatchUpload  = {};
        viewBatchFlushed = false;
        viewObjectAuxOffsets.clear();
        viewObjectMotionValid.clear();
        viewSet3Groups.clear();
        frameExposure = {1.f, 1.f, 1.f, 0.f};
    }

    void DrawBindingContext::SetFrameExposure(float preExposure, float invPreExposure, float prevPreExposure, float residualExposureLog2) noexcept
    {
        frameExposure = {preExposure, invPreExposure, prevPreExposure, residualExposureLog2};
    }

    void DrawBindingContext::ClearPerFrameCaches()
    {
        batchUploader.Reset();
        viewBatchUpload  = {};
        viewBatchFlushed = false;
        viewObjectAuxOffsets.clear();
        viewObjectMotionValid.clear();
        viewSet3Groups.clear();
        cacheGraph    = 0;
        frameExposure = {1.f, 1.f, 1.f, 0.f};
    }

    void DrawBindingContext::Reset()
    {
        ClearPerFrameCaches();
        materialCache.Reset();
        cacheSlot         = {};
        pointClampSampler = {};
        frameExposure     = {1.f, 1.f, 1.f, 0.f};
    }

    FrameOperationResult
    DrawBindingContext::PrepareViewBatch(FrameGraphBuildContext &context, const PreparedViewData &view, MotionLookupFn motionLookup)
    {
        batchUploader.BeginFrame(cacheGraph != 0u ? cacheGraph : context.GetGraphId());
        viewBatchUpload  = {};
        viewBatchFlushed = false;
        viewSet3Groups.clear();

        const size_t objCount = view.preparedObjects.size();
        viewObjectAuxOffsets.assign(objCount, 0u);
        viewObjectMotionValid.assign(objCount, 0u);
        if (objCount == 0u) {
            viewBatchFlushed = true;
            return FrameOperationComplete{};
        }

        std::vector<uint32_t> objAuxIndex(objCount, UINT32_MAX);
        std::vector<uint32_t> objDrawFlags(objCount, 0u);
        const auto            collectItems = [&](std::span<const PreparedDrawItem> items) {
            for (const auto &item : items) {
                if (item.objectIndex < objCount) {
                    objAuxIndex[item.objectIndex]  = item.auxIndex;
                    objDrawFlags[item.objectIndex] = item.drawFlags;
                }
            }
        };
        collectItems(view.preparedShadowCasters);
        collectItems(view.preparedDraws);

        for (size_t i = 0; i < objCount; ++i) {
            const auto    &obj      = view.preparedObjects[i];
            const uint32_t flags    = objDrawFlags[i];
            const uint32_t auxIndex = objAuxIndex[i];

            std::shared_ptr<const RenderSkinningData> curSkin;
            std::shared_ptr<const RenderInstanceData> curInst;
            uint32_t                                  curAuxOffset = 0u;

            if ((flags & PREPARED_DRAW_SKINNED) != 0u && auxIndex != UINT32_MAX) {
                if (!view.skinning || auxIndex >= view.skinning->size()) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared skinned draw is missing its skinning palette"};
                }
                curSkin  = view.skinning->at(auxIndex);
                auto off = batchUploader.AppendSkinning(curSkin, false);
                if (const auto *error = std::get_if<FrameError>(&off)) {
                    return *error;
                }
                curAuxOffset = std::get<uint32_t>(off);
            } else if ((flags & PREPARED_DRAW_INSTANCED) != 0u && auxIndex != UINT32_MAX) {
                if (!view.instances || auxIndex >= view.instances->size()) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared instanced draw is missing its instance transforms"};
                }
                curInst  = view.instances->at(auxIndex);
                auto off = batchUploader.AppendInstances(curInst, false);
                if (const auto *error = std::get_if<FrameError>(&off)) {
                    return *error;
                }
                curAuxOffset = std::get<uint32_t>(off);
            }

            Matrix4  prevWorld     = obj.world;
            uint32_t prevAuxOffset = 0u;
            bool     motionValid   = false;
            if (motionLookup) {
                const ViewObjectMotionInfo motion = motionLookup(obj, curSkin, curInst);
                motionValid                       = motion.valid;
                prevWorld                         = motion.valid ? motion.prevWorld : obj.world;
                if (curSkin) {
                    const auto &prevSkin = (motion.valid && motion.prevSkin) ? motion.prevSkin : curSkin;
                    auto        off      = batchUploader.AppendSkinning(prevSkin, true);
                    if (const auto *error = std::get_if<FrameError>(&off)) {
                        return *error;
                    }
                    prevAuxOffset = std::get<uint32_t>(off);
                } else if (curInst) {
                    const auto &prevInst = (motion.valid && motion.prevInstances) ? motion.prevInstances : curInst;
                    auto        off      = batchUploader.AppendInstances(prevInst, true);
                    if (const auto *error = std::get_if<FrameError>(&off)) {
                        return *error;
                    }
                    prevAuxOffset = std::get<uint32_t>(off);
                }
            }

            SceneObjectGpuData gpuObj;
            gpuObj.world               = obj.world;
            gpuObj.prevWorld           = prevWorld;
            gpuObj.boundsCenterRadius  = BoundsToCenterRadius(obj.worldBounds, obj.world);
            gpuObj.entityId            = obj.entity.entity.index;
            gpuObj.flags               = flags;
            gpuObj.materialParamOffset = 0u;
            gpuObj.auxOffset           = prevAuxOffset;
            (void)batchUploader.AppendObject(gpuObj);

            viewObjectAuxOffsets[i]  = curAuxOffset;
            viewObjectMotionValid[i] = motionValid ? 1u : 0u;
        }

        auto flushed = batchUploader.Flush(context);
        if (const auto *error = std::get_if<FrameError>(&flushed)) {
            return *error;
        }
        viewBatchUpload  = std::get<SceneDynamicBatchUploadResult>(std::move(flushed));
        viewBatchFlushed = true;
        return FrameOperationComplete{};
    }

    void DrawBindingContext::SyncDrawAuxOffsets(std::span<PipelineSceneDraw> draws) const noexcept
    {
        for (auto &draw : draws) {
            draw.auxOffset = GetObjectAuxOffset(draw.sceneObjectIndex);
        }
    }

    std::variant<FrameError, FrameBindingGroupUse> DrawBindingContext::GetOrBuildSet3Group(FrameGraphBuildContext &context, ShaderHandle shader)
    {
        for (const auto &[cachedShader, group] : viewSet3Groups) {
            if (cachedShader == shader) {
                return group;
            }
        }
        auto built = batchUploader.BuildSet3Group(context, shader, viewBatchUpload);
        if (const auto *error = std::get_if<FrameError>(&built)) {
            return *error;
        }
        const auto &group = std::get<FrameBindingGroupUse>(built);
        viewSet3Groups.emplace_back(shader, group);
        return group;
    }

    std::variant<FrameError, std::vector<PipelineSceneDraw>> DrawBindingContext::ResolveDraws(FrameGraphBuildContext &context,
                                                                                              const PreparedViewData &view,
                                                                                              PreparedDrawList        list,
                                                                                              Name                    tag,
                                                                                              Rect2D                  scissor,
                                                                                              const ShaderVariant    *pipelineValues)
    {
        if (tag.Empty() || !scissor.extent.width || !scissor.extent.height) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Draw resolution requires a technique tag and non-empty scissor"};
        }
        const auto                    &items = (list == PreparedDrawList::SHADOW_CASTERS) ? view.preparedShadowCasters : view.preparedDraws;
        std::vector<PipelineSceneDraw> out;
        out.reserve(items.size());

        for (const auto &item : items) {
            if (item.objectIndex >= view.preparedObjects.size()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared draw item objectIndex is out of range"};
            }
            if (!item.mesh.IsValid() || !item.material.IsValid()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared draw item requires valid mesh and material handles"};
            }
            const auto &obj       = view.preparedObjects[item.objectIndex];
            const bool  skinned   = (item.drawFlags & PREPARED_DRAW_SKINNED) != 0u;
            const bool  instanced = (item.drawFlags & PREPARED_DRAW_INSTANCED) != 0u;
            if (skinned && instanced) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared draw item cannot combine skinning and instancing"};
            }

            std::shared_ptr<const RenderSkinningData> skinning;
            std::shared_ptr<const RenderInstanceData> instances;
            uint32_t                                  instanceCount = 1u;
            if (skinned) {
                if (!view.skinning || item.auxIndex == UINT32_MAX || item.auxIndex >= view.skinning->size() || !view.skinning->at(item.auxIndex)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared skinned draw is missing its skinning snapshot"};
                }
                skinning = view.skinning->at(item.auxIndex);
            } else if (instanced) {
                if (!view.instances || item.auxIndex == UINT32_MAX || item.auxIndex >= view.instances->size() || !view.instances->at(item.auxIndex) ||
                    view.instances->at(item.auxIndex)->transforms.empty()) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared instanced draw is missing its instance transforms"};
                }
                instances     = view.instances->at(item.auxIndex);
                instanceCount = static_cast<uint32_t>(instances->transforms.size());
            }

            const auto vertexMask = context.ResolveMeshVertexMask(item.mesh, instanced);
            if (!vertexMask) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh vertex semantic mask is unavailable for draw resolution"};
            }
            auto matRes = context.ResolveMaterialBinding(item.material, tag, *vertexMask, skinned, pipelineValues);
            if (const auto *error = std::get_if<FrameError>(&matRes)) {
                return *error;
            }
            auto mat = std::get<ResolvedMaterialBinding>(std::move(matRes));
            if (!mat.shader.IsValid()) {
                continue;
            }

            const MaterialBindingQuery query{
                .shader             = mat.shader,
                .instance           = item.material,
                .instanceVersion    = mat.instanceVersion,
                .templateVersion    = mat.templateVersion,
                .textureVersionHash = mat.textureVersionHash,
                .usesBindless       = mat.usesBindless,
                .paramBuffer        = mat.paramBuffer,
                .paramOffset        = mat.paramOffset,
                .paramSize          = mat.paramSize,
                .uniformBinding     = mat.uniformBinding,
                .textures           = mat.textures,
                .samplers           = mat.samplers,
            };
            auto set2Res = materialCache.Resolve(context, query);
            if (const auto *error = std::get_if<FrameError>(&set2Res)) {
                return *error;
            }

            auto meshRes = context.ResolveMeshDraw(item.mesh, item.lodIndex, item.subMeshIndex, mat.shader, instanceCount);
            if (const auto *error = std::get_if<FrameError>(&meshRes)) {
                return *error;
            }

            PipelineSceneDraw resolved;
            resolved.item             = item;
            resolved.entity           = obj.entity;
            resolved.world            = obj.world;
            resolved.worldBounds      = obj.worldBounds;
            resolved.meshResource     = obj.meshResource;
            resolved.materialResource = obj.materialResource;
            resolved.temporalReset    = obj.temporalReset;
            resolved.skinning         = std::move(skinning);
            resolved.instances        = std::move(instances);
            resolved.material         = std::move(mat);
            resolved.mesh             = std::get<ResolvedMeshDraw>(std::move(meshRes));
            resolved.set2Group        = std::get<FrameBindingGroupUse>(std::move(set2Res));
            resolved.scissor          = scissor;
            resolved.instanceCount    = instanceCount;
            resolved.sceneObjectIndex = item.objectIndex;
            resolved.auxOffset        = GetObjectAuxOffset(item.objectIndex);
            out.push_back(std::move(resolved));
        }
        return out;
    }

    RasterDraw DrawBindingContext::MakeBaseRasterDraw(const PipelineSceneDraw &src)
    {
        RasterDraw draw;
        draw.shader     = src.material.shader;
        draw.vertices   = src.mesh.vertices;
        draw.attributes = src.mesh.attributes;
        draw.indexed    = src.mesh.indexed;
        draw.scissor    = src.scissor;
        draw.blend      = src.material.renderState.blend;
        draw.depth      = src.material.renderState.depth;
        draw.cullMode   = src.material.renderState.cullMode;
        return draw;
    }

    void DrawBindingContext::FillDrawPushConstants(RasterDraw &draw, const ShaderReflection &reflection, const SceneDrawPushConstants &push) noexcept
    {
        if (reflection.pushConstants.empty()) {
            draw.pushConstants = {};
            return;
        }
        ShaderStageFlags stages{};
        for (const auto &pc : reflection.pushConstants) {
            stages |= pc.stageFlags;
        }
        if (stages.value == 0u) {
            stages = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        }
        draw.pushConstants        = {};
        draw.pushConstants.stages = stages;
        draw.pushConstants.size   = static_cast<uint32_t>(sizeof(SceneDrawPushConstants));
        std::memcpy(draw.pushConstants.data.data(), &push, sizeof(SceneDrawPushConstants));
    }

    bool DrawBindingContext::ShaderDeclaresSlot(const FrameGraphBuildContext &context, ShaderHandle shader, uint32_t set, uint32_t binding) noexcept
    {
        const auto refl = context.GetShaderReflection(shader);
        if (!refl) {
            return false;
        }
        return std::ranges::any_of(refl->resources, [set, binding](const auto &res) { return res.set == set && res.binding == binding; });
    }

    bool DrawBindingContext::AnyDrawUsesSlot(const FrameGraphBuildContext      &context,
                                             std::span<const PipelineSceneDraw> draws,
                                             uint32_t                           set,
                                             uint32_t                           binding) noexcept
    {
        return std::ranges::any_of(draws, [&context, set, binding](const PipelineSceneDraw &draw) {
            return ShaderDeclaresSlot(context, draw.material.shader, set, binding);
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

    FrameOperationResult
    DrawBindingContext::ValidatePerDrawAuxContracts(const FrameGraphBuildContext &context, ShaderHandle shader, const PipelineSceneDraw &src) const
    {
        const bool shaderWantsSkin = ShaderDeclaresSlot(context, shader, shared::SkinningBatchBindings::gSkinningPalette.set,
                                                        shared::SkinningBatchBindings::gSkinningPalette.binding);
        if (bool(src.skinning) != shaderWantsSkin) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Scene material skin input does not match its skeletal instance"};
        }
        const bool shaderWantsInst = ShaderDeclaresSlot(context, shader, shared::InstanceBatchBindings::gInstanceTransforms.set,
                                                        shared::InstanceBatchBindings::gInstanceTransforms.binding);
        if (bool(src.instances) != shaderWantsInst) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Scene material instance input does not match its instanced draw"};
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindGlobal(FrameGraphBuildContext &context, PassResourceBindings &bindings, bool needsPointSampler)
    {
        const auto                &frame = *context.GetInputs().prepared;
        const shared::GlobalParams params{{static_cast<float>(frame.timeSeconds), frame.deltaSeconds, 0.f, 0.f}, frameExposure};
        if (!std::isfinite(params.frameTime.x) || !std::isfinite(params.frameTime.y)) {
            return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = "Frame time exceeds shader float range"};
        }
        if (const auto result = bindings.UniformData(shared::GlobalBlockBindings::gGlobal, params); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        if (needsPointSampler) {
            if (!pointClampSampler.IsValid()) {
                Sampler::Descriptor desc;
                desc.minFilter = desc.magFilter = Filter::NEAREST;
                desc.mipmapMode                 = MipFilter::NEAREST;
                desc.addressModeU = desc.addressModeV = desc.addressModeW = WrapMode::CLAMP_TO_EDGE;
                const auto created                                        = context.CreateSampler(desc);
                if (const auto *error = std::get_if<FrameError>(&created)) {
                    return *error;
                }
                pointClampSampler = std::get<SamplerHandle>(created);
            }
            return bindings.Sampler(shared::GlobalBlockBindings::gPointClampSampler, pointClampSampler);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindOpaqueDraws(FrameGraphBuildContext            &context,
                                                             const shared::OpaquePassParams    &params,
                                                             std::span<const PipelineSceneDraw> draws,
                                                             const PassResourceBindings        &lighting,
                                                             const PassResourceBindings        &environment,
                                                             const PassResourceBindings        &gi,
                                                             std::vector<RasterDraw>           &boundDraws)
    {
        if (draws.empty()) {
            return FrameOperationComplete{};
        }
        struct PassBindings {
            PassResourceBindings bindings{shared::GetOpaquePassReflection()};
            bool                 ready = false;
        };
        struct HoistedPassSets {
            ShaderHandle         shader;
            FrameBindingGroupUse set0, set1, set3;
        };
        std::array<PassBindings, 2>  passes;
        std::vector<HoistedPassSets> hoistedSets;
        PassResourceBindings         global(shared::GetGlobalBlockReflection());
        const bool                   needsPointSampler = AnyDrawUsesSlot(context, draws, shared::GlobalBlockBindings::gPointClampSampler.set,
                                                                         shared::GlobalBlockBindings::gPointClampSampler.binding);
        if (const auto result = BindGlobal(context, global, needsPointSampler); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        boundDraws.reserve(boundDraws.size() + draws.size());
        constexpr uint32_t kInvariantSetMask = (1u << 0) | (1u << 1);

        for (const auto &src : draws) {
            const ShaderHandle shader  = src.material.shader;
            const auto         reflPtr = context.GetShaderReflection(shader);
            if (!reflPtr) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection unavailable for opaque draw"};
            }
            if (const auto auxCheck = ValidatePerDrawAuxContracts(context, shader, src); std::holds_alternative<FrameError>(auxCheck)) {
                return auxCheck;
            }
            const auto &reflection = *reflPtr;
            auto        hoistedIt  = std::ranges::find(hoistedSets, shader, &HoistedPassSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                const auto passResource = std::ranges::find_if(reflection.resources, [](const auto &resource) {
                    return resource.set == shared::OpaquePassBindings::gOpaquePass.set &&
                           resource.binding == shared::OpaquePassBindings::gOpaquePass.binding;
                });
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
                if (const auto  result = PassResourceBindings::ApplySets(context, shader, kInvariantSetMask, invariantGroups, groups);
                    const auto *error  = std::get_if<FrameError>(&result)) {
                    return FrameError{.code = error->code, .message = "Shader does not match the scene pass declarations: " + error->message};
                }
                auto set3Res = GetOrBuildSet3Group(context, shader);
                if (const auto *error = std::get_if<FrameError>(&set3Res)) {
                    return FrameError{.code = error->code, .message = "Shader does not match the scene pass declarations: " + error->message};
                }
                hoistedSets.push_back({shader, std::move(groups[0]), std::move(groups[1]), std::get<FrameBindingGroupUse>(std::move(set3Res))});
                hoistedIt = hoistedSets.end() - 1;
            }

            RasterDraw draw = MakeBaseRasterDraw(src);
            draw.groups[0]  = hoistedIt->set0;
            draw.groups[1]  = hoistedIt->set1;
            draw.groups[2]  = src.set2Group;
            draw.groups[3]  = hoistedIt->set3;

            const uint32_t               objIdx = src.item.objectIndex;
            const SceneDrawPushConstants push{
                .objectIndex         = objIdx,
                .materialParamOffset = src.material.paramOffset,
                .auxOffset           = GetObjectAuxOffset(objIdx),
                .flags               = BuildDrawPushFlags(src, GetObjectMotionValid(objIdx)),
            };
            FillDrawPushConstants(draw, reflection, push);
            boundDraws.push_back(std::move(draw));
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindTransparentDraws(FrameGraphBuildContext              &context,
                                                                  const shared::TransparentPassParams &transparentParams,
                                                                  std::span<const PipelineSceneDraw>   draws,
                                                                  GraphImageHandle                     sceneColor,
                                                                  GraphImageHandle                     sceneDepth,
                                                                  SamplerHandle                        colorSampler,
                                                                  const PassResourceBindings          &lighting,
                                                                  const PassResourceBindings          &environment,
                                                                  const PassResourceBindings          &gi,
                                                                  std::vector<RasterDraw>             &boundDraws)
    {
        if (draws.empty()) {
            return FrameOperationComplete{};
        }
        struct HoistedPassSets {
            ShaderHandle         shader;
            FrameBindingGroupUse set0, set1, set3;
        };
        std::vector<HoistedPassSets> hoistedSets;
        PassResourceBindings         global(shared::GetGlobalBlockReflection());
        const bool                   needsPointSampler = AnyDrawUsesSlot(context, draws, shared::GlobalBlockBindings::gPointClampSampler.set,
                                                                         shared::GlobalBlockBindings::gPointClampSampler.binding);
        if (const auto result = BindGlobal(context, global, needsPointSampler); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        boundDraws.reserve(boundDraws.size() + draws.size());
        constexpr uint32_t kInvariantSetMask = (1u << 0) | (1u << 1);

        for (const auto &src : draws) {
            const ShaderHandle shader  = src.material.shader;
            const auto         reflPtr = context.GetShaderReflection(shader);
            if (!reflPtr) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection unavailable for transparent draw"};
            }
            if (const auto auxCheck = ValidatePerDrawAuxContracts(context, shader, src); std::holds_alternative<FrameError>(auxCheck)) {
                return auxCheck;
            }
            const auto &reflection = *reflPtr;
            const auto  find       = [&](auto slot) {
                return std::find_if(reflection.resources.begin(), reflection.resources.end(),
                                           [&](const auto &resource) { return resource.set == slot.set && resource.binding == slot.binding; });
            };
            auto hoistedIt = std::ranges::find(hoistedSets, shader, &HoistedPassSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                PassResourceBindings passBindings(shared::GetTransparentPassReflection());
                const auto           slot0 = find(shared::TransparentPassBindings::gTransparentPass);
                if (slot0 != reflection.resources.end()) {
                    if (const auto result =
                            passBindings.UniformData(shared::TransparentPassBindings::gTransparentPass, transparentParams, slot0->type);
                        std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                }
                if (sceneColor.graph != 0 && find(shared::TransparentPassBindings::gSceneColor) != reflection.resources.end()) {
                    if (const auto result = passBindings.Image(shared::TransparentPassBindings::gSceneColor, sceneColor);
                        std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                }
                if (sceneDepth.graph != 0 && find(shared::TransparentPassBindings::gSceneDepth) != reflection.resources.end()) {
                    if (const auto result = passBindings.Image(shared::TransparentPassBindings::gSceneDepth, sceneDepth);
                        std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                }
                if (find(shared::TransparentPassBindings::gSceneColorSampler) != reflection.resources.end()) {
                    if (const auto result = passBindings.Sampler(shared::TransparentPassBindings::gSceneColorSampler, colorSampler);
                        std::holds_alternative<FrameError>(result)) {
                        return result;
                    }
                }
                const PassResourceBindings *invariantGroups[]{&global, &passBindings, &lighting, &environment, &gi};
                FrameBindingGroups          groups{};
                if (const auto  result = PassResourceBindings::ApplySets(context, shader, kInvariantSetMask, invariantGroups, groups);
                    const auto *error  = std::get_if<FrameError>(&result)) {
                    return FrameError{.code = error->code, .message = "Transparent shader does not match pass declarations: " + error->message};
                }
                auto set3Res = GetOrBuildSet3Group(context, shader);
                if (const auto *error = std::get_if<FrameError>(&set3Res)) {
                    return FrameError{.code = error->code, .message = "Transparent shader does not match draw declarations: " + error->message};
                }
                hoistedSets.push_back({shader, std::move(groups[0]), std::move(groups[1]), std::get<FrameBindingGroupUse>(std::move(set3Res))});
                hoistedIt = hoistedSets.end() - 1;
            }

            RasterDraw draw = MakeBaseRasterDraw(src);
            draw.groups[0]  = hoistedIt->set0;
            draw.groups[1]  = hoistedIt->set1;
            draw.groups[2]  = src.set2Group;
            draw.groups[3]  = hoistedIt->set3;

            const uint32_t               objIdx = src.item.objectIndex;
            const SceneDrawPushConstants push{
                .objectIndex         = objIdx,
                .materialParamOffset = src.material.paramOffset,
                .auxOffset           = GetObjectAuxOffset(objIdx),
                .flags               = BuildDrawPushFlags(src, GetObjectMotionValid(objIdx)),
            };
            FillDrawPushConstants(draw, reflection, push);
            boundDraws.push_back(std::move(draw));
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult DrawBindingContext::BindShadowDraws(FrameGraphBuildContext            &context,
                                                             std::span<const PipelineSceneDraw> casters,
                                                             const Matrix4                     &projection,
                                                             bool                               enableDepthPancaking,
                                                             std::vector<RasterDraw>           &draws)
    {
        std::vector<uint32_t> indices(casters.size());
        for (uint32_t i = 0; i < static_cast<uint32_t>(casters.size()); ++i) {
            indices[i] = i;
        }
        return BindShadowDraws(context, casters, indices, projection, enableDepthPancaking, draws);
    }

    FrameOperationResult DrawBindingContext::BindShadowDraws(FrameGraphBuildContext            &context,
                                                             std::span<const PipelineSceneDraw> baseCasters,
                                                             std::span<const uint32_t>          casterIndices,
                                                             const Matrix4                     &projection,
                                                             bool                               enableDepthPancaking,
                                                             std::vector<RasterDraw>           &draws)
    {
        if (casterIndices.empty()) {
            return FrameOperationComplete{};
        }
        struct HoistedPassSets {
            ShaderHandle         shader;
            FrameBindingGroupUse set0, set1, set3;
        };
        std::vector<HoistedPassSets> hoistedSets;
        PassResourceBindings         pass(shared::GetShadowPassReflection());
        PassResourceBindings         global(shared::GetGlobalBlockReflection());
        const bool                   needsPointSampler = std::ranges::any_of(casterIndices, [&](uint32_t idx) {
            return ShaderDeclaresSlot(context, baseCasters[idx].material.shader, shared::GlobalBlockBindings::gPointClampSampler.set,
                                                        shared::GlobalBlockBindings::gPointClampSampler.binding);
        });
        if (const auto result = BindGlobal(context, global, needsPointSampler); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        if (const auto written = pass.UniformData(shared::ShadowPassBindings::gShadowPass,
                                                  shared::ShadowPassParams{projection, {enableDepthPancaking ? 1.f : 0.f, 0.f, 0.f, 0.f}});
            std::holds_alternative<FrameError>(written)) {
            return written;
        }
        draws.reserve(draws.size() + casterIndices.size());
        constexpr uint32_t kInvariantSetMask = (1u << 0) | (1u << 1);

        for (const uint32_t casterIdx : casterIndices) {
            const auto        &src     = baseCasters[casterIdx];
            const ShaderHandle shader  = src.material.shader;
            const auto         reflPtr = context.GetShaderReflection(shader);
            if (!reflPtr) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection unavailable for shadow draw"};
            }
            if (const auto auxCheck = ValidatePerDrawAuxContracts(context, shader, src); std::holds_alternative<FrameError>(auxCheck)) {
                return auxCheck;
            }
            auto hoistedIt = std::ranges::find(hoistedSets, shader, &HoistedPassSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                const PassResourceBindings *invariantGroups[]{&global, &pass};
                FrameBindingGroups          groups{};
                if (const auto  result = PassResourceBindings::ApplySets(context, shader, kInvariantSetMask, invariantGroups, groups);
                    const auto *error  = std::get_if<FrameError>(&result)) {
                    return FrameError{.code = error->code, .message = "Shadow shader does not match pass declarations: " + error->message};
                }
                auto set3Res = GetOrBuildSet3Group(context, shader);
                if (const auto *error = std::get_if<FrameError>(&set3Res)) {
                    return FrameError{.code = error->code, .message = "Shadow shader does not match draw declarations: " + error->message};
                }
                hoistedSets.push_back({shader, std::move(groups[0]), std::move(groups[1]), std::get<FrameBindingGroupUse>(std::move(set3Res))});
                hoistedIt = hoistedSets.end() - 1;
            }

            RasterDraw draw = MakeBaseRasterDraw(src);
            draw.groups[0]  = hoistedIt->set0;
            draw.groups[1]  = hoistedIt->set1;
            draw.groups[2]  = src.set2Group;
            draw.groups[3]  = hoistedIt->set3;

            const uint32_t               objIdx = src.item.objectIndex;
            const SceneDrawPushConstants push{
                .objectIndex         = objIdx,
                .materialParamOffset = src.material.paramOffset,
                .auxOffset           = GetObjectAuxOffset(objIdx),
                .flags               = BuildDrawPushFlags(src, GetObjectMotionValid(objIdx)),
            };
            FillDrawPushConstants(draw, *reflPtr, push);
            draws.push_back(std::move(draw));
        }
        return FrameOperationComplete{};
    }

} // namespace sky::aurora
