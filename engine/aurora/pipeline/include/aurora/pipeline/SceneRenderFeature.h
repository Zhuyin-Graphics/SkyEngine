//
// Created on 2026/10/20.
//

#pragma once

#include <array>
#include <aurora/pipeline/SceneBloom.h>
#include <aurora/pipeline/SceneGi.h>
#include <aurora/pipeline/SceneTsaa.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/SceneMedium.h>
#include <aurora/renderer/SceneViewSettings.h>
#include <aurora/shader/ShaderFileSystem.h>
#include <concepts>
#include <core/file/FileSystem.h>
#include <core/math/Vector3.h>
#include <type_traits>
#include <utility>

namespace sky::aurora {
    class ShaderFileSystem;
    struct FramePacket;
    struct SceneEnvironmentQuality {
        static constexpr uint32_t MAX_IMAGE_DIMENSION     = 4096;
        static constexpr uint32_t MAX_INTEGRATION_SAMPLES = 4096;
        static constexpr uint32_t MAX_CACHE_ENTRIES       = 64;
        static constexpr uint32_t MAX_RESOLUTION_DIVISOR  = 16;
        Extent2D                  transmittanceExtent{256, 64};
        Extent2D                  atmosphereIncidentExtent{32, 32};
        Extent2D                  cloudOpticalDepthExtent{256, 256};
        Extent2D                  cloudScatteringExtent{64, 64};
        Extent2D                  skyExtent{128, 64};
        Extent2D                  diffuseExtent{32, 16};
        Extent2D                  brdfExtent{64, 64};
        uint32_t                  specularMipLevels         = 6;
        uint32_t                  transmittanceSamples      = 64;
        uint32_t                  atmosphereIncidentSamples = 24;
        uint32_t                  diffuseSamples            = 64;
        uint32_t                  specularSamples           = 64;
        uint32_t                  brdfSamples               = 128;
        uint32_t                  lookupCacheEntries        = 4;
        uint32_t                  brdfCacheEntries          = 1;
        bool                      cachedLighting            = true;
        SceneMediumRenderQuality  medium{.resolutionDivisor = 4};
    };
    std::optional<RendererError> ValidateSceneEnvironmentQuality(const SceneEnvironmentQuality &);
    struct SceneRenderPipelineConfig {
        SceneEnvironmentQuality environment{};
        // Desktop optional depth prepass; mobile and TBDR memoryless devices always skip it.
        bool                 enableDepthPrepass = false;
        ScenePipelineProfile profile            = ScenePipelineProfile::AUTO;
    };
    // Diffuse irradiance, roughness-prefiltered specular, then BRDF integration; all are linear 2D images.
    using SceneEnvironmentInputs = std::array<std::optional<RenderResourceKey>, 3>;
    std::vector<ShaderVariant> ScenePipelineRequests(const ShaderVariantSchema &schema, ScenePipelineProfile profile = ScenePipelineProfile::DESKTOP);
    FrameExtensionPayload
    SceneViewInput(Name feature, ViewportId output, const SceneViewSettings &settings, const SceneEnvironmentInputs &environment = {});
    std::shared_ptr<IFrameGraphFeature> CreateSceneRenderFeature(Name name, ShaderResources shaders, const SceneEnvironmentQuality &quality = {});
    std::shared_ptr<IFrameGraphFeature> CreateSceneRenderFeature(Name                              name,
                                                                 std::shared_ptr<ShaderFileSystem> sources  = {},
                                                                 FileSystemPtr                     products = {},
                                                                 const SceneEnvironmentQuality    &quality  = {});
    std::optional<RendererError>
    RegisterScenePass(FramePacket &, RenderFeatureId, ShaderResources shaders, const SceneRenderPipelineConfig &config = {});
    template <typename Quality>
        requires std::same_as<std::remove_cvref_t<Quality>, SceneEnvironmentQuality>
    std::optional<RendererError> RegisterScenePass(FramePacket &packet, RenderFeatureId id, ShaderResources shaders, Quality &&quality)
    {
        return RegisterScenePass(packet, id, std::move(shaders), SceneRenderPipelineConfig{.environment = std::forward<Quality>(quality)});
    }
    std::optional<RendererError>
    RegisterScenePass(FramePacket &, RenderFeatureId, std::shared_ptr<ShaderFileSystem> sources = {}, FileSystemPtr products = {});
    std::optional<RendererError> RegisterScenePass(
        FramePacket &, RenderFeatureId, std::shared_ptr<ShaderFileSystem> sources, FileSystemPtr products, const SceneRenderPipelineConfig &config);
    template <typename Quality>
        requires std::same_as<std::remove_cvref_t<Quality>, SceneEnvironmentQuality>
    std::optional<RendererError>
    RegisterScenePass(FramePacket &packet, RenderFeatureId id, std::shared_ptr<ShaderFileSystem> sources, FileSystemPtr products, Quality &&quality)
    {
        return RegisterScenePass(packet, id, std::move(sources), std::move(products),
                                 SceneRenderPipelineConfig{.environment = std::forward<Quality>(quality)});
    }
} // namespace sky::aurora
