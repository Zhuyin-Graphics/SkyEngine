//
// Created on 2026/10/23.
//

#include "SceneHighlightRenderer.h"

#include "InstanceBatch.h"
#include "SceneBatch.h"
#include "SelectionMaskPass.h"
#include "SelectionOutlinePass.h"
#include "SkinningBatch.h"
#include <algorithm>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/rhi/Device.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstring>
#include <set>
#include <tuple>

namespace sky::aurora {
    namespace {
        constexpr uint32_t MAGIC = 0x53484C31;
        struct Header {
            uint32_t            magic = MAGIC, count = 0;
            SceneHighlightStyle style;
        };

        FrameOperationResult CompileVariant(FrameFeaturePrepareContext &context,
                                            const ShaderResources      &shaders,
                                            API                         backend,
                                            const char                 *path,
                                            const ShaderVariant        *variant,
                                            ShaderPtr                  &shader)
        {
            if (shader)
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
            shader = std::get<ShaderPtr>(created);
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
        // Keep malformed oversized requests bounded; Validate reports the explicit count error.
        const Header header{MAGIC, static_cast<uint32_t>(std::min<size_t>(entities.size(), 8193)), style};
        result.bytes.resize(sizeof(header) + (header.count <= 8192 ? entities.size_bytes() : 0));
        std::memcpy(result.bytes.data(), &header, sizeof(header));
        if (!entities.empty() && header.count <= 8192)
            std::memcpy(result.bytes.data() + sizeof(header), entities.data(), entities.size_bytes());
        return result;
    }

    bool IsSceneHighlightInput(const FrameExtensionPayload &input)
    {
        if (CastExtensionSnapshot<SceneHighlightSnapshot>(input.snapshot) != nullptr)
            return true;
        uint32_t magic = 0;
        if (input.bytes.size() >= sizeof(magic))
            std::memcpy(&magic, input.bytes.data(), sizeof(magic));
        return magic == MAGIC;
    }

    std::optional<RendererError> ValidateSceneHighlightInput(const FrameExtensionPayload &input)
    {
        const auto invalid = [] { return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene highlight input"}; };
        if (input.outputs.size() != 1 || !input.outputs.front().IsValid() || !input.resources.empty())
            return invalid();
        if (const auto *snap = CastExtensionSnapshot<SceneHighlightSnapshot>(input.snapshot))
            return ValidateStyleAndEntities(snap->style, snap->entities);
        if (input.bytes.size() < sizeof(Header))
            return invalid();
        Header header;
        std::memcpy(&header, input.bytes.data(), sizeof(header));
        if (header.magic != MAGIC || header.count > 8192 || input.bytes.size() != sizeof(Header) + header.count * sizeof(RenderEntityRef))
            return invalid();
        std::vector<RenderEntityRef> entities(header.count);
        if (header.count)
            std::memcpy(entities.data(), input.bytes.data() + sizeof(Header), header.count * sizeof(RenderEntityRef));
        return ValidateStyleAndEntities(header.style, entities);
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
            found = true;
            if (const auto *snap = CastExtensionSnapshot<SceneHighlightSnapshot>(input.snapshot)) {
                result.style    = snap->style;
                result.entities = snap->entities;
                continue;
            }
            Header header;
            std::memcpy(&header, input.bytes.data(), sizeof(header));
            result.style = header.style;
            result.entities.resize(header.count);
            if (header.count)
                std::memcpy(result.entities.data(), input.bytes.data() + sizeof(header), header.count * sizeof(RenderEntityRef));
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

    FrameOperationResult SceneHighlightRenderer::Render(FrameGraphBuildContext                 &context,
                                                        const FrameRenderTarget                &target,
                                                        const Matrix4                          &projection,
                                                        GraphImageHandle                        sceneDepth,
                                                        RenderDepthMode                         depthMode,
                                                        const SceneHighlightStyle              &style,
                                                        std::span<const ResolvedRasterDraw>     selected,
                                                        SceneTsaaRenderer::SkinningUploadCache *skinningCache,
                                                        SceneTsaaRenderer::InstanceUploadCache *instanceCache)
    {
        if (selected.empty())
            return FrameOperationComplete{};
        if (!maskShader || !maskSkinnedShader || !maskInstancedShader || !outlineShader)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Highlight programs were not prepared before graph construction"};

        SceneTsaaRenderer::SkinningUploadCache  localSkinCache;
        SceneTsaaRenderer::InstanceUploadCache  localInstCache;
        SceneTsaaRenderer::SkinningUploadCache &skinUploads = skinningCache ? *skinningCache : localSkinCache;
        SceneTsaaRenderer::InstanceUploadCache &instUploads = instanceCache ? *instanceCache : localInstCache;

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

        FrameRasterPass mask;
        mask.color        = std::get<GraphImageHandle>(image);
        mask.profileLabel = "scene.highlight.mask";
        mask.clear        = {0.f, 0.f, 0.f, 0.f};
        mask.depth        = RasterDepthAttachment{.image = std::get<GraphImageHandle>(depth), .clear = reverseDepth ? 0.f : 1.f};

        for (const auto &source : selected) {
            const bool useSkinning  = static_cast<bool>(source.skinning);
            const bool useInstances = !useSkinning && static_cast<bool>(source.instances);

            RasterDraw draw       = source.draw;
            draw.shader           = useSkinning ? maskSkinnedShader : (useInstances ? maskInstancedShader : maskShader);
            draw.blend            = {};
            draw.depth            = {.test = true, .write = true, .compare = reverseDepth ? CompareOp::GREATER_OR_EQUAL : CompareOp::LESS_OR_EQUAL};
            auto retainedBindings = ResolveRasterBindings(draw);
            retainedBindings.uniforms.clear();
            retainedBindings.storage.clear();
            retainedBindings.images.clear();
            retainedBindings.samplers.clear();
            result = SetRasterBindings(draw, std::move(retainedBindings));
            if (const auto *error = std::get_if<FrameError>(&result))
                return *error;

            const auto findAttr = [&](const char *semantic, uint32_t semanticIndex, Format format) {
                return std::ranges::find_if(draw.attributes, [&](const auto &a) {
                    return a.semantic == semantic && a.semanticIndex == semanticIndex && a.format == format;
                });
            };
            const auto position = findAttr("POSITION", 0, Format::F_RGB32);
            if (position == draw.attributes.end())
                return FrameError{FrameErrorCode::UNSUPPORTED, "Highlight requires float3 POSITION0"};
            std::vector<RasterVertexAttribute> attrs;
            auto                         posAttr = *position;
            posAttr.location                     = 0;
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

            PassResourceBindings batch(shared::GetSceneBatchReflection());
            result = batch.UniformData(shared::SceneBatchBindings::gSceneBatch, shared::SceneBatchParams{source.world});
            if (const auto *error = std::get_if<FrameError>(&result))
                return *error;

            if (useSkinning) {
                RasterBufferRange range;
                if (const auto found = skinUploads.find(source.skinning.get()); found != skinUploads.end()) {
                    range = found->second;
                } else {
                    auto uploaded = context.Upload(std::as_bytes(std::span{source.skinning->matrices}), BufferUsageFlagBit::STORAGE);
                    if (const auto *error = std::get_if<FrameError>(&uploaded))
                        return *error;
                    range = std::get<RasterBufferRange>(uploaded);
                    skinUploads.emplace(source.skinning.get(), range);
                }
                PassResourceBindings skin(shared::GetSkinningBatchReflection());
                result = skin.Storage(shared::SkinningBatchBindings::gSkinningPalette, range);
                if (const auto *error = std::get_if<FrameError>(&result))
                    return *error;
                const PassResourceBindings *groups[]{&passBindings, &batch, &skin};
                result = PassResourceBindings::Apply(context, draw, groups);
                if (const auto *error = std::get_if<FrameError>(&result))
                    return *error;
            } else if (useInstances) {
                RasterBufferRange range;
                if (const auto found = instUploads.find(source.instances.get()); found != instUploads.end()) {
                    range = found->second;
                } else {
                    auto uploaded = context.Upload(std::as_bytes(std::span{source.instances->transforms}), BufferUsageFlagBit::STORAGE);
                    if (const auto *error = std::get_if<FrameError>(&uploaded))
                        return *error;
                    range = std::get<RasterBufferRange>(uploaded);
                    instUploads.emplace(source.instances.get(), range);
                }
                PassResourceBindings inst(shared::GetInstanceBatchReflection());
                result = inst.Storage(shared::InstanceBatchBindings::gInstanceTransforms, range);
                if (const auto *error = std::get_if<FrameError>(&result))
                    return *error;
                const PassResourceBindings *groups[]{&passBindings, &batch, &inst};
                result = PassResourceBindings::Apply(context, draw, groups);
                if (const auto *error = std::get_if<FrameError>(&result))
                    return *error;
            } else {
                const PassResourceBindings *groups[]{&passBindings, &batch};
                result = PassResourceBindings::Apply(context, draw, groups);
                if (const auto *error = std::get_if<FrameError>(&result))
                    return *error;
            }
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
        maskShader.Reset(nullptr);
        maskSkinnedShader.Reset(nullptr);
        maskInstancedShader.Reset(nullptr);
        outlineShader.Reset(nullptr);
    }
} // namespace sky::aurora
