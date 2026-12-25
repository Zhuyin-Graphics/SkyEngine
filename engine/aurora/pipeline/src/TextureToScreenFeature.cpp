#include <aurora/pipeline/TextureToScreenFeature.h>

#include "TextureToScreenPass.h"
#include <aurora/renderer/PassResourceBindings.h>
#include <cmath>

namespace sky::aurora {
    namespace {
        class TextureToScreenFeature final : public IFrameGraphFeature {
        public:
            TextureToScreenFeature(Name name, RenderTechniqueData code) : name(name), code(std::move(code))
            {
            }
            Name GetName() const override
            {
                return name;
            }
            std::optional<RendererError> Validate(const FrameExtensionPayload &payload) const override
            {
                const auto *snap = CastExtensionSnapshot<TextureToScreenSnapshot>(payload.snapshot);
                if (!snap || !payload.bytes.empty() ||
                    !((payload.outputs.size() == 2 && payload.resources.empty()) || (payload.outputs.size() == 1 && payload.resources.size() == 1)))
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Texture pass requires one output and one image source"};
                for (const auto &outVp : payload.outputs) {
                    if (!outVp.IsValid())
                        return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Texture pass requires valid viewport ids"};
                }
                if (payload.outputs.size() == 2 && payload.outputs[0] == payload.outputs[1])
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Texture pass source and output viewports must differ"};
                if (!std::isfinite(snap->tint.x) || !std::isfinite(snap->tint.y) || !std::isfinite(snap->tint.z) || !std::isfinite(snap->tint.w))
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Texture pass tint must be finite"};
                return {};
            }
            FrameOperationResult BuildFrame(FrameGraphBuildContext &context, const FrameExtensionPayload &payload) override
            {
                if (const auto error = Validate(payload))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
                const auto *snap   = CastExtensionSnapshot<TextureToScreenSnapshot>(payload.snapshot);
                const auto  output = context.GetOutput(payload.outputs.front());
                const auto  image  = payload.resources.empty() ? context.ResolveViewOutput({payload.outputs.back(), snap->revision})
                                                               : context.ResolveImage(payload.resources.front());
                if (!output || !image)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Texture pass input or output is unavailable"};
                const uint32_t epoch = context.GetDeviceEpoch();
                if ((epoch != 0u && cachedDeviceEpoch != 0u && epoch != cachedDeviceEpoch) ||
                    (shader.IsValid() && epoch != 0u && shader.epoch != 0u && shader.epoch != epoch)) {
                    shader  = {};
                    sampler = {};
                }
                if (epoch != 0u) {
                    cachedDeviceEpoch = epoch;
                }
                if (!shader.IsValid()) {
                    const auto created = context.CreateShader(code);
                    if (const auto *error = std::get_if<FrameError>(&created))
                        return *error;
                    shader = std::get<ShaderHandle>(created);
                }
                if (!sampler.IsValid()) {
                    Sampler::Descriptor descriptor;
                    descriptor.addressModeU = descriptor.addressModeV = descriptor.addressModeW = WrapMode::CLAMP_TO_EDGE;
                    const auto created                                                          = context.CreateSampler(descriptor);
                    if (const auto *error = std::get_if<FrameError>(&created))
                        return *error;
                    sampler = std::get<SamplerHandle>(created);
                }
                const auto           slot = shared::TextureToScreenPassBindings::gTextureToScreen;
                PassResourceBindings bindings(shared::GetTextureToScreenPassReflection());
                const auto           uniform = bindings.UniformData(slot, shared::TextureToScreenParams{snap->tint});
                if (std::holds_alternative<FrameError>(uniform))
                    return uniform;
                const auto sampled = bindings.Image(shared::TextureToScreenPassBindings::gSourceTexture, *image);
                if (std::holds_alternative<FrameError>(sampled))
                    return sampled;
                const auto sampling = bindings.Sampler(shared::TextureToScreenPassBindings::gSourceSampler, sampler);
                if (std::holds_alternative<FrameError>(sampling))
                    return sampling;
                RasterDraw draw;
                draw.shader              = shader;
                draw.command.vertexCount = 3;
                draw.scissor.extent      = output->output.extent;
                const PassResourceBindings *groups[]{&bindings};
                if (const auto result = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(result))
                    return result;
                FrameRasterPass pass;
                pass.color = output->color;
                pass.draws.push_back(std::move(draw));
                const auto rendered = context.Fullscreen(std::move(pass));
                if (std::holds_alternative<FrameError>(rendered))
                    return rendered;
                return context.Export(output->color);
            }
            void OnRetired() override
            {
                shader            = {};
                sampler           = {};
                cachedDeviceEpoch = 0u;
            }

        private:
            Name                name;
            RenderTechniqueData code;
            ShaderHandle        shader;
            SamplerHandle       sampler;
            uint32_t            cachedDeviceEpoch = 0u;
        };

        FrameExtensionPayload MakePayload(Name feature, ViewportId output, Vector4 tint, uint64_t revision)
        {
            FrameExtensionPayload payload;
            payload.feature = feature;
            payload.outputs = {output};
            auto snap       = std::make_shared<TextureToScreenSnapshot>();
            snap->tint      = tint;
            snap->revision  = revision;
            payload.snapshot = std::move(snap);
            return payload;
        }
    } // namespace

    std::shared_ptr<IFrameGraphFeature> CreateTextureToScreenFeature(Name name, RenderTechniqueData shader)
    {
        return std::make_shared<TextureToScreenFeature>(name, std::move(shader));
    }
    FrameExtensionPayload TextureToScreenInput(Name feature, ViewportId output, ViewOutputRef source, Vector4 tint)
    {
        auto payload = MakePayload(feature, output, tint, source.revision);
        payload.outputs.push_back(source.viewport);
        return payload;
    }
    FrameExtensionPayload TextureToScreenInput(Name feature, ViewportId output, RenderResourceKey source, Vector4 tint)
    {
        auto payload = MakePayload(feature, output, tint, 0);
        payload.resources.push_back(source);
        return payload;
    }
} // namespace sky::aurora
