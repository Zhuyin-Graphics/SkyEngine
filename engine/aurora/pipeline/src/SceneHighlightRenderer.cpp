//
// Created on 2026/10/23.
//

#include "SceneHighlightRenderer.h"

#include "SelectionMaskPass.h"
#include "SelectionOutlinePass.h"
#include <algorithm>
#include <aurora/pipeline/SceneDynamicBatchUploader.h>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstring>
#include <set>
#include <tuple>

namespace sky::aurora {
    namespace {
        FrameOperationResult CompileVariant(FrameFeaturePrepareContext &context,
                                            const ShaderResources      &shaders,
                                            API                         backend,
                                            const char                 *path,
                                            const ShaderVariant        *variant,
                                            ShaderHandle               &shader)
        {
            if (shader.IsValid())
                return FrameOperationComplete{};
            ShaderTechnique technique{.vertex   = {.relativePath = path, .entry = "VSMain"},
                                      .fragment = {.relativePath = path, .entry = "FSMain"}};
            if (variant) {
                technique.variant = *variant;
            }
            const auto compiled = CompileShaderTechnique(shaders, backend, technique);
            if (const auto *error = std::get_if<RendererError>(&compiled))
                return FrameError{FrameErrorCode::COMPILE_FAILED, error->message};
            const auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<FrameError>(&created))
                return *error;
            shader = std::get<ShaderHandle>(created);
            return FrameOperationComplete{};
        }

        std::optional<RendererError> ValidateStyleAndEntities(const SceneHighlightStyle &style, std::span<const RenderEntityRef> entities)
        {
            const auto invalid = [] { return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene highlight input"}; };
            if (entities.size() > 8192 || !std::isfinite(style.width) || style.width < 1 || style.width > 4)
                return invalid();
            for (const auto &color : {style.visible, style.occluded})
                for (float value : color.v)
                    if (!std::isfinite(value) || value < 0 || value > 1)
                        return invalid();
            std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>> identities;
            for (const auto &entity : entities) {
                if (!entity.scene.IsValid() || !entity.entity.IsValid() ||
                    !identities.emplace(entity.scene.index, entity.scene.generation, entity.entity.index, entity.entity.generation).second)
                    return invalid();
            }
            return {};
        }
    } // namespace

    FrameExtensionPayload
    SceneHighlightInput(Name feature, ViewportId output, std::span<const RenderEntityRef> entities, const SceneHighlightStyle &style)
    {
        FrameExtensionPayload result;
        result.feature = feature;
        result.outputs = {output};
        auto snap      = std::make_shared<SceneHighlightSnapshot>();
        snap->style    = style;
        // Keep malformed oversized requests bounded; Validate reports the explicit count error.
        const size_t copyCount = std::min<size_t>(entities.size(), 8193u);
        snap->entities.assign(entities.begin(), entities.begin() + static_cast<ptrdiff_t>(copyCount));
        result.snapshot = std::move(snap);
        return result;
    }

    bool IsSceneHighlightInput(const FrameExtensionPayload &input)
    {
        return CastExtensionSnapshot<SceneHighlightSnapshot>(input.snapshot) != nullptr;
    }

    std::optional<RendererError> ValidateSceneHighlightInput(const FrameExtensionPayload &input)
    {
        const auto invalid = [] { return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene highlight input"}; };
        if (input.outputs.size() != 1 || !input.outputs.front().IsValid() || !input.resources.empty() || !input.bytes.empty())
            return invalid();
        const auto *snap = CastExtensionSnapshot<SceneHighlightSnapshot>(input.snapshot);
        if (!snap)
            return invalid();
        return ValidateStyleAndEntities(snap->style, snap->entities);
    }

    std::variant<FrameError, SceneHighlightData> ReadSceneHighlightInput(const FrameGraphBuildContext &context, Name feature, ViewportId output)
    {
        SceneHighlightData result;
        bool               found = false;
        for (const auto &input : context.GetInputs().prepared->extensions) {
            if (input.feature != feature || !IsSceneHighlightInput(input))
                continue;
            if (const auto error = ValidateSceneHighlightInput(input))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
            if (input.outputs.front() != output)
                continue;
            if (found)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate scene highlight inputs"};
            found            = true;
            const auto *snap = CastExtensionSnapshot<SceneHighlightSnapshot>(input.snapshot);
            result.style     = snap->style;
            result.entities  = snap->entities;
        }
        return result;
    }

    FrameOperationResult SceneHighlightRenderer::Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders)
    {
        const API backend = context.GetRendererInfo().backend;
        auto      mask    = maskShader;
        auto      skinned = maskSkinnedShader;
        auto      inst    = maskInstancedShader;
        auto      outline = outlineShader;

        ShaderVariant staticVar;
        staticVar.entries.push_back({Name("SKINNED"), 0});
        ShaderVariant skinnedVar;
        skinnedVar.entries.push_back({Name("SKINNED"), 1});
        ShaderVariant instancedVar;
        instancedVar.entries.push_back({Name("SKINNED"), 0});
        instancedVar.entries.push_back({Name("INSTANCED"), 1});

        if (const auto r = CompileVariant(context, shaders, backend, "aurora/pipeline/SelectionMask.slang", &staticVar, mask);
            std::holds_alternative<FrameError>(r))
            return r;
        if (const auto r = CompileVariant(context, shaders, backend, "aurora/pipeline/SelectionMask.slang", &skinnedVar, skinned);
            std::holds_alternative<FrameError>(r))
            return r;
        if (const auto r = CompileVariant(context, shaders, backend, "aurora/pipeline/SelectionMask.slang", &instancedVar, inst);
            std::holds_alternative<FrameError>(r))
            return r;
        if (const auto r = CompileVariant(context, shaders, backend, "aurora/pipeline/SelectionOutline.slang", nullptr, outline);
            std::holds_alternative<FrameError>(r))
            return r;

        maskShader          = std::move(mask);
        maskSkinnedShader   = std::move(skinned);
        maskInstancedShader = std::move(inst);
        outlineShader       = std::move(outline);
        return FrameOperationComplete{};
    }

    FrameOperationResult SceneHighlightRenderer::Render(FrameGraphBuildContext            &context,
                                                        const FrameRenderTarget           &target,
                                                        const Matrix4                     &projection,
                                                        GraphImageHandle                   sceneDepth,
                                                        RenderDepthMode                    depthMode,
                                                        const SceneHighlightStyle         &style,
                                                        std::span<const PipelineSceneDraw> selected,
                                                        DrawBindingContext                *drawBindings)
    {
        if (selected.empty())
            return FrameOperationComplete{};
        if (!maskShader.IsValid() || !maskSkinnedShader.IsValid() || !maskInstancedShader.IsValid() || !outlineShader.IsValid())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Highlight programs were not prepared before graph construction"};

        Image::Descriptor desc;
        desc.extent      = {target.output.extent.width, target.output.extent.height, 1};
        desc.format      = PixelFormat::RGBA8_UNORM;
        desc.usage       = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
        const auto image = context.CreateImage(desc);
        if (const auto *error = std::get_if<FrameError>(&image))
            return *error;
        desc.format      = PixelFormat::D32;
        desc.usage       = ImageUsageFlagBit::DEPTH_STENCIL;
        const auto depth = context.CreateImage(desc);
        if (const auto *error = std::get_if<FrameError>(&depth))
            return *error;

        const bool           reverseDepth = depthMode == RenderDepthMode::REVERSE;
        PassResourceBindings passBindings(shared::GetSelectionMaskPassReflection());
        auto                 result = passBindings.UniformData(shared::SelectionMaskPassBindings::gSelectionMask,
                                                               shared::SelectionMaskParams{projection, {reverseDepth ? 1.f : 0.f, 0, 0, 0}});
        if (const auto *error = std::get_if<FrameError>(&result))
            return *error;
        result = passBindings.Image(shared::SelectionMaskPassBindings::gSceneDepth, sceneDepth);
        if (const auto *error = std::get_if<FrameError>(&result))
            return *error;

        const bool                    useSharedBatch = drawBindings && drawBindings->HasViewBatch();
        SceneDynamicBatchUploader     localUploader;
        SceneDynamicBatchUploadResult localUpload;
        std::vector<uint32_t>         localObjIndices;
        std::vector<uint32_t>         localAuxOffsets;
        if (!useSharedBatch) {
            localUploader.BeginFrame(context.GetGraphId());
            localObjIndices.reserve(selected.size());
            localAuxOffsets.reserve(selected.size());
            for (const auto &source : selected) {
                uint32_t auxOff = 0u;
                if (source.skinning) {
                    auto off = localUploader.AppendSkinning(source.skinning, false);
                    if (const auto *error = std::get_if<FrameError>(&off))
                        return *error;
                    auxOff = std::get<uint32_t>(off);
                } else if (source.instances) {
                    auto off = localUploader.AppendInstances(source.instances, false);
                    if (const auto *error = std::get_if<FrameError>(&off))
                        return *error;
                    auxOff = std::get<uint32_t>(off);
                }
                SceneObjectGpuData gpuObj;
                gpuObj.world     = source.world;
                gpuObj.prevWorld = source.world;
                gpuObj.entityId  = source.entity.entity.index;
                localObjIndices.push_back(localUploader.AppendObject(gpuObj));
                localAuxOffsets.push_back(auxOff);
            }
            auto flushed = localUploader.Flush(context);
            if (const auto *error = std::get_if<FrameError>(&flushed))
                return *error;
            localUpload = std::get<SceneDynamicBatchUploadResult>(std::move(flushed));
        }

        struct HoistedMaskSets {
            ShaderHandle         shader;
            FrameBindingGroupUse set1, set3;
        };
        std::vector<HoistedMaskSets> hoistedSets;
        const PassResourceBindings  *passGroups[]{&passBindings};

        FrameRasterPass mask;
        mask.color        = std::get<GraphImageHandle>(image);
        mask.profileLabel = "scene.highlight.mask";
        mask.clear        = {0.f, 0.f, 0.f, 0.f};
        mask.depth        = RasterDepthAttachment{.image = std::get<GraphImageHandle>(depth), .clear = reverseDepth ? 0.f : 1.f};
        mask.draws.reserve(selected.size());

        for (size_t i = 0; i < selected.size(); ++i) {
            const auto &source       = selected[i];
            const bool  useSkinning  = static_cast<bool>(source.skinning);
            const bool  useInstances = !useSkinning && static_cast<bool>(source.instances);

            RasterDraw draw = DrawBindingContext::MakeBaseRasterDraw(source);
            draw.shader     = useSkinning ? maskSkinnedShader : (useInstances ? maskInstancedShader : maskShader);
            draw.blend      = {};
            draw.depth      = {.test = true, .write = true, .compare = reverseDepth ? CompareOp::GREATER_OR_EQUAL : CompareOp::LESS_OR_EQUAL};
            draw.groups     = {};

            const auto findAttr = [&](const char *semantic, uint32_t semanticIndex, Format format) {
                return std::ranges::find_if(draw.attributes, [&](const auto &a) {
                    return a.semantic == semantic && a.semanticIndex == semanticIndex && a.format == format;
                });
            };
            const auto position = findAttr("POSITION", 0, Format::F_RGB32);
            if (position == draw.attributes.end())
                return FrameError{FrameErrorCode::UNSUPPORTED, "Highlight requires float3 POSITION0"};
            std::vector<RasterVertexAttribute> attrs;
            auto                               posAttr = *position;
            posAttr.location                           = 0;
            attrs.push_back(std::move(posAttr));

            if (useSkinning) {
                const auto joints = std::ranges::find_if(draw.attributes, [](const auto &a) {
                    return a.semantic == "JOINTS" && a.semanticIndex == 0 &&
                           (a.format == Format::U_RGBA8 || a.format == Format::U_RGBA16 || a.format == Format::U_RGBA32);
                });
                const auto weights = std::ranges::find_if(draw.attributes, [](const auto &a) {
                    return a.semantic == "WEIGHTS" && a.semanticIndex == 0 && a.format == Format::F_RGBA32;
                });
                if (joints == draw.attributes.end() || weights == draw.attributes.end())
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Skinned highlight requires uint4 JOINTS0 and float4 WEIGHTS0"};
                auto jAttr     = *joints;
                jAttr.location = 1;
                auto wAttr     = *weights;
                wAttr.location = 2;
                attrs.push_back(std::move(jAttr));
                attrs.push_back(std::move(wAttr));
            }
            draw.attributes = std::move(attrs);

            const auto reflPtr = context.GetShaderReflection(draw.shader);
            if (!reflPtr)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Highlight shader reflection is unavailable"};

            auto hoistedIt = std::ranges::find(hoistedSets, draw.shader, &HoistedMaskSets::shader);
            if (hoistedIt == hoistedSets.end()) {
                FrameBindingGroups groups{};
                result = PassResourceBindings::ApplySets(context, draw.shader, 1u << 1, passGroups, groups);
                if (const auto *error = std::get_if<FrameError>(&result))
                    return *error;
                auto set3Res = useSharedBatch ? drawBindings->GetOrBuildSet3Group(context, draw.shader)
                                              : localUploader.BuildSet3Group(context, draw.shader, localUpload);
                if (const auto *error = std::get_if<FrameError>(&set3Res))
                    return *error;
                hoistedSets.push_back({draw.shader, std::move(groups[1]), std::get<FrameBindingGroupUse>(std::move(set3Res))});
                hoistedIt = hoistedSets.end() - 1;
            }
            draw.groups[1] = hoistedIt->set1;
            draw.groups[3] = hoistedIt->set3;

            const uint32_t objIdx = useSharedBatch ? source.item.objectIndex : localObjIndices[i];
            const uint32_t auxOff = useSharedBatch ? drawBindings->GetObjectAuxOffset(objIdx) : localAuxOffsets[i];
            const uint32_t flags  = (useSkinning ? kDrawPushFlagSkinned : 0u) | (useInstances ? kDrawPushFlagInstanced : 0u);
            const SceneDrawPushConstants push{
                .objectIndex         = objIdx,
                .materialParamOffset = 0u,
                .auxOffset           = auxOff,
                .flags               = flags,
            };
            DrawBindingContext::FillDrawPushConstants(draw, *reflPtr, push);
            mask.draws.push_back(std::move(draw));
        }

        result = context.Raster(std::move(mask));
        if (const auto *error = std::get_if<FrameError>(&result))
            return *error;

        PassResourceBindings                 outline(shared::GetSelectionOutlinePassReflection());
        const shared::SelectionOutlineParams params{
            style.visible, style.occluded, {float(target.output.extent.width), float(target.output.extent.height), style.width, 0}};
        result = outline.UniformData(shared::SelectionOutlinePassBindings::gSelectionOutline, params);
        if (const auto *error = std::get_if<FrameError>(&result))
            return *error;
        result = outline.Image(shared::SelectionOutlinePassBindings::gSelectionImage, std::get<GraphImageHandle>(image));
        if (const auto *error = std::get_if<FrameError>(&result))
            return *error;

        RasterDraw draw;
        draw.shader              = outlineShader;
        draw.scissor.extent      = target.output.extent;
        draw.command.vertexCount = 3;
        draw.blend               = {.blendEn  = true,
                                    .srcColor = BlendFactor::SRC_ALPHA,
                                    .dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA,
                                    .srcAlpha = BlendFactor::ZERO,
                                    .dstAlpha = BlendFactor::ONE};
        const PassResourceBindings *groups[]{&outline};
        result = PassResourceBindings::Apply(context, draw, groups);
        if (const auto *error = std::get_if<FrameError>(&result))
            return *error;

        FrameRasterPass composite;
        composite.color        = target.color;
        composite.profileLabel = "scene.highlight.outline";
        composite.load         = LoadOp::LOAD;
        composite.draws.push_back(std::move(draw));
        return context.Fullscreen(std::move(composite));
    }

    void SceneHighlightRenderer::Reset()
    {
        maskShader          = {};
        maskSkinnedShader   = {};
        maskInstancedShader = {};
        outlineShader       = {};
    }
} // namespace sky::aurora
