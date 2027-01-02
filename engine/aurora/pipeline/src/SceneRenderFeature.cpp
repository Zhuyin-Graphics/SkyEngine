//
// Created on 2026/10/20.
//

#include <aurora/pipeline/SceneRenderFeature.h>

#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/RenderCommands.h>

namespace sky::aurora {
    std::vector<ShaderVariant> ScenePipelineRequests(const ShaderVariantSchema &schema, ScenePipelineProfile profile)
    {
        if (ResolveScenePipelineProfile(profile) == ScenePipelineProfile::MOBILE) {
            const Name key("AURORA_MOBILE_PROFILE");
            if (const auto *entry = schema.FindEntry(key); entry && entry->domain == ShaderVariantDomain::PIPELINE) {
                return {ShaderVariant{{{key, 1u, entry->type}}}};
            }
        }
        return {ShaderVariant{}};
    }

    std::shared_ptr<IFrameGraphFeature> CreateSceneRenderFeature(Name name, ShaderResources shaders, const SceneEnvironmentQuality &quality)
    {
        return CreateSceneRenderPipeline(name, std::move(shaders), SceneRenderPipelineConfig{.environment = quality});
    }

    std::shared_ptr<IFrameGraphFeature>
    CreateSceneRenderFeature(Name name, std::shared_ptr<ShaderFileSystem> sources, FileSystemPtr products, const SceneEnvironmentQuality &quality)
    {
        ShaderResources resources;
        resources.mode     = products ? ShaderResourceMode::PRODUCTS : ShaderResourceMode::DEVELOPMENT;
        resources.sources  = std::move(sources);
        resources.products = std::move(products);
        return CreateSceneRenderFeature(name, std::move(resources), quality);
    }

    std::optional<RendererError>
    RegisterScenePass(FramePacket &packet, RenderFeatureId id, ShaderResources shaders, const SceneRenderPipelineConfig &config)
    {
        if (!id.IsValid())
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene pass registration requires a feature ID"};
        if (!IsValidScenePipelineProfile(config.profile))
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene pass pipeline profile is out of range"};
        if (const auto error = ValidateSceneEnvironmentQuality(config.environment))
            return error;
        const Name name("aurora.scene");
        packet.featureCommands.push_back(RegisterRenderFeature{id, name, CreateSceneRenderPipeline(name, std::move(shaders), config)});
        return {};
    }

    std::optional<RendererError>
    RegisterScenePass(FramePacket &packet, RenderFeatureId id, std::shared_ptr<ShaderFileSystem> sources, FileSystemPtr products)
    {
        return RegisterScenePass(packet, id, std::move(sources), std::move(products), SceneRenderPipelineConfig{});
    }

    std::optional<RendererError> RegisterScenePass(FramePacket                      &packet,
                                                   RenderFeatureId                   id,
                                                   std::shared_ptr<ShaderFileSystem> sources,
                                                   FileSystemPtr                     products,
                                                   const SceneRenderPipelineConfig  &config)
    {
        ShaderResources resources;
        resources.mode     = products ? ShaderResourceMode::PRODUCTS : ShaderResourceMode::DEVELOPMENT;
        resources.sources  = std::move(sources);
        resources.products = std::move(products);
        return RegisterScenePass(packet, id, std::move(resources), config);
    }

    FrameExtensionPayload
    SceneViewInput(Name feature, ViewportId output, const SceneViewSettings &settings, const SceneEnvironmentInputs &environment)
    {
        FrameExtensionPayload payload;
        payload.feature                      = feature;
        payload.outputs                      = {output};
        payload.requireSceneGeometry         = settings.gi.enabled;
        payload.conservativeRasterVisibility = settings.tsaa.mode == SceneTsaaMode::TSAA;
        auto snap                            = std::make_shared<SceneViewSnapshot>();
        snap->settings                       = settings;
        snap->environment                    = environment;
        for (const auto &entry : environment) {
            if (entry) {
                payload.resources.push_back(*entry);
            }
        }
        payload.snapshot = std::move(snap);
        return payload;
    }
} // namespace sky::aurora
