//
// Created on 2026/10/20.
//

#include <aurora/pipeline/SceneRenderFeature.h>

#include "MaterialBlock.h"
#include "SceneMaterialBindings.h"
#include <algorithm>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/RenderCommands.h>
#include <cstring>

namespace sky::aurora {
    namespace {
        ShaderReflection BuildMaterialReflection(const Shader &shader)
        {
            ShaderReflection material        = shader.GetReflection();
            const auto       outsideMaterial = [](const auto &value) { return value.set != shared::MaterialBlockBindings::gMaterial.set; };
            std::erase_if(material.resources, outsideMaterial);
            std::erase_if(material.declarations, outsideMaterial);
            std::erase_if(material.blocks, outsideMaterial);
            std::erase_if(material.declaredBlocks, outsideMaterial);
            std::erase_if(material.nativeBindings, outsideMaterial);
            for (const auto &declaration : material.declarations) {
                const auto present = std::ranges::any_of(
                    material.resources, [&](const auto &resource) { return resource.set == declaration.set && resource.binding == declaration.binding; });
                if (!present)
                    material.resources.push_back(declaration);
            }
            return material;
        }

        std::optional<FrameError> ValidateMaterialParameters(const Shader &shader, const RenderMaterialParameters &parameters)
        {
            if (parameters.set != shared::MaterialBlockBindings::gMaterial.set &&
                (!parameters.values.empty() || !parameters.images.empty() || !parameters.samplers.empty()))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameters must belong to the Material set"};
            const auto add = [&](Name name) -> std::optional<FrameError> {
                ShaderParameterHandle handle;
                const auto            status = shader.GetParameterTable().Resolve(name, shared::MaterialBlockBindings::gMaterial.set, handle);
                if (status != ShaderParameterLookup::READY && status != ShaderParameterLookup::INACTIVE)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameter is unknown or ambiguous: " + std::string(name.GetStr())};
                const ShaderParameterEntry *entry = nullptr;
                shader.GetParameterTable().Resolve(handle, entry);
                if (!entry)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material parameter handle is stale"};
                return {};
            };
            for (const auto &value : parameters.values)
                if (const auto error = add(value.name))
                    return *error;
            for (const auto &image : parameters.images)
                if (const auto error = add(image.name))
                    return *error;
            for (const auto &sampler : parameters.samplers)
                if (const auto error = add(sampler.name))
                    return *error;
            return {};
        }

        struct SceneInputWire {
            uint32_t                hdr;
            float                   exposure, environmentIntensity;
            RenderExposureMode      exposureMode;
            uint32_t                referenceMedium;
            float                   lensTransmittance;
            RenderToneMapMode       toneMap;
            uint32_t                atmosphereMultipleScattering, cloudMultipleScattering;
            Vector3                 groundAlbedo;
            uint32_t                environmentEnabled;
            SceneGiSettings         gi;
            uint32_t                bloomEnabled;
            float                   bloomThreshold, bloomSoftKnee, bloomIntensity, bloomScatter, bloomClamp, bloomAnamorphicRatio;
            Vector3                 bloomAnamorphicTint;
            uint32_t                tsaaMode;
            float                   historyWeight, varianceGamma, sharpen;
            uint32_t                tsaaDebug, statistics;
            std::array<uint32_t, 3> images{};
        };
        static_assert(sizeof(Vector3) == 3 * sizeof(uint32_t) && sizeof(SceneGiSettings) == 20 * sizeof(uint32_t));
        static_assert(sizeof(SceneInputWire) == 52 * sizeof(uint32_t));
    } // namespace

    const ShaderReflection *SceneMaterialReflectionCache::FindOrBuild(const Shader &shader)
    {
        const Key key{&shader, shader.GetParameterTable().generation};
        if (const auto found = entries.find(key); found != entries.end())
            return &found->second;
        if (entries.size() >= kMaxEntries)
            entries.clear();
        const auto [inserted, _] = entries.emplace(key, BuildMaterialReflection(shader));
        return &inserted->second;
    }

    std::variant<FrameError, ShaderReflection> SceneMaterialSchema(const Shader &shader, const RenderMaterialParameters &parameters)
    {
        if (const auto error = ValidateMaterialParameters(shader, parameters))
            return *error;
        return BuildMaterialReflection(shader);
    }

    std::variant<FrameError, const ShaderReflection *>
    SceneMaterialSchemaRef(const Shader &shader, const RenderMaterialParameters &parameters, SceneMaterialReflectionCache &cache)
    {
        if (const auto error = ValidateMaterialParameters(shader, parameters))
            return *error;
        return cache.FindOrBuild(shader);
    }

    FrameOperationResult
    BindSceneMaterial(FrameGraphBuildContext &context, const RenderMaterialParameters &parameters, PassResourceBindings &bindings)
    {
        for (const auto &value : parameters.values)
            if (const auto result = bindings.Data(value.name, value.value); std::holds_alternative<FrameError>(result))
                return result;
        for (const auto &value : parameters.images) {
            const auto image = context.ResolveImage(value.resource);
            if (!image)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material image version is not available in this graph"};
            if (const auto result = bindings.Image(value.name, *image); std::holds_alternative<FrameError>(result))
                return result;
        }
        for (const auto &value : parameters.samplers) {
            auto sampler = context.CreateSampler(value.descriptor);
            if (const auto *error = std::get_if<FrameError>(&sampler))
                return *error;
            if (const auto result = bindings.Sampler(value.name, std::get<SamplerPtr>(std::move(sampler)));
                std::holds_alternative<FrameError>(result))
                return result;
        }
        return FrameOperationComplete{};
    }

    std::vector<ShaderVariant> ScenePipelineRequests(const ShaderVariantSchema &)
    {
        return {ShaderVariant{}};
    }

    std::shared_ptr<IFrameGraphFeature>
    CreateSceneRenderFeature(Name name, ShaderResources shaders, const SceneEnvironmentQuality &quality)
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
    RegisterScenePass(FramePacket &packet, RenderFeatureId id, ShaderResources shaders, const SceneEnvironmentQuality &quality)
    {
        if (!id.IsValid())
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Scene pass registration requires a feature ID"};
        if (const auto error = ValidateSceneEnvironmentQuality(quality))
            return error;
        const Name name("aurora.scene");
        packet.featureCommands.push_back(RegisterRenderFeature{id, name, CreateSceneRenderFeature(name, std::move(shaders), quality)});
        return {};
    }

    std::optional<RendererError>
    RegisterScenePass(FramePacket &packet, RenderFeatureId id, std::shared_ptr<ShaderFileSystem> sources, FileSystemPtr products)
    {
        return RegisterScenePass(packet, id, std::move(sources), std::move(products), {});
    }

    std::optional<RendererError> RegisterScenePass(FramePacket                      &packet,
                                                   RenderFeatureId                   id,
                                                   std::shared_ptr<ShaderFileSystem> sources,
                                                   FileSystemPtr                     products,
                                                   const SceneEnvironmentQuality    &quality)
    {
        ShaderResources resources;
        resources.mode     = products ? ShaderResourceMode::PRODUCTS : ShaderResourceMode::DEVELOPMENT;
        resources.sources  = std::move(sources);
        resources.products = std::move(products);
        return RegisterScenePass(packet, id, std::move(resources), quality);
    }

    FrameExtensionPayload
    SceneViewInput(Name feature, ViewportId output, const SceneViewSettings &settings, const SceneEnvironmentInputs &environment)
    {
        FrameExtensionPayload payload;
        payload.feature                      = feature;
        payload.outputs                      = {output};
        payload.requireSceneGeometry         = settings.gi.enabled;
        payload.conservativeRasterVisibility = settings.tsaa.mode == SceneTsaaMode::TSAA;
        SceneInputWire input{.hdr                          = settings.hdr,
                             .exposure                     = settings.exposure,
                             .environmentIntensity         = settings.environmentIntensity,
                             .exposureMode                 = settings.exposureMode,
                             .referenceMedium              = settings.referenceMedium,
                             .lensTransmittance            = settings.lensTransmittance,
                             .toneMap                      = settings.toneMap,
                             .atmosphereMultipleScattering = settings.atmosphereMultipleScattering,
                             .cloudMultipleScattering      = settings.cloudMultipleScattering,
                             .groundAlbedo                 = settings.groundAlbedo,
                             .environmentEnabled           = settings.environmentEnabled,
                             .gi                           = settings.gi,
                             .bloomEnabled                 = settings.bloom.enabled ? 1u : 0u,
                             .bloomThreshold               = settings.bloom.threshold,
                             .bloomSoftKnee                = settings.bloom.softKnee,
                             .bloomIntensity               = settings.bloom.intensity,
                             .bloomScatter                 = settings.bloom.scatter,
                             .bloomClamp                   = settings.bloom.clamp,
                             .bloomAnamorphicRatio         = settings.bloom.anamorphicRatio,
                             .bloomAnamorphicTint          = settings.bloom.anamorphicTint,
                             .tsaaMode                     = static_cast<uint32_t>(settings.tsaa.mode),
                             .historyWeight                = settings.tsaa.historyWeight,
                             .varianceGamma                = settings.tsaa.varianceGamma,
                             .sharpen                      = settings.tsaa.sharpen,
                             .tsaaDebug                    = static_cast<uint32_t>(settings.tsaa.debug),
                             .statistics                   = settings.tsaa.statistics ? 1u : 0u};
        for (size_t i = 0; i < environment.size(); ++i) {
            if (environment[i]) {
                payload.resources.push_back(*environment[i]);
                input.images[i] = static_cast<uint32_t>(payload.resources.size());
            }
        }
        payload.bytes.resize(sizeof(input));
        std::memcpy(payload.bytes.data(), &input, sizeof(input));
        return payload;
    }
} // namespace sky::aurora
