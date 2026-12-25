#pragma once

#include <array>
#include <aurora/pipeline/SceneMediumLayout.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <aurora/renderer/RendererTypes.h>
#include <core/math/Vector2.h>
#include <core/math/Vector4.h>
#include <optional>
#include <variant>

namespace sky::aurora {
    struct SceneVolume {
        uint32_t steps = 0, lightSteps = 4;
        Vector3  rayleigh{};
        float    rayleighHeight = 8000.f;
        float    mieScattering = 0.f, mieAbsorption = 0.f, mieHeight = 1200.f, mieAnisotropy = 0.8f;
        float    planetRadius = 6360000.f, atmosphereHeight = 80000.f;
        float    fogAlbedo = 0.9f, fogAnisotropy = 0.f, fogNoise = 0.f, fogNoiseScale = 500.f;
        float    cloudBase = 2000.f, cloudThickness = 1000.f, cloudScale = 5000.f, cloudCoverage = 0.f, cloudEdge = 0.15f;
        float    cloudExtinction = 0.002f, cloudAlbedo = 0.95f, cloudAnisotropy = 0.7f, ambient = 0.1f;
        Vector3  cloudColor{1.f, 1.f, 1.f};
        Vector2  cloudOffset{};
        Vector3  sunDirection{0.f, 1.f, 0.f}, moonDirection{0.f, -1.f, 0.f};
        Vector3  sunRadiance{}, moonRadiance{};
        Vector3  skyRadiance{};
        Vector3  lightingCacheOrigin{};
        bool     cachedLighting               = false;
        bool     atmosphereMultipleScattering = false;
        bool     cloudMultipleScattering      = true;
        Vector3  groundAlbedo{};
        bool     volumetricFog = false;
    };

    struct SceneHeightFog {
        Vector3     color{0.5f, 0.5f, 0.5f};
        float       extinction  = 0.f;
        float       baseHeight  = 0.f;
        float       scaleHeight = 1000.f;
        float       maxDistance = 100000.f;
        SceneVolume volume;
        float       directionalExponent      = 4.f;
        float       directionalStartDistance = 100.f;
    };

    // Borrowed handles from the current frame graph, never persistent history.
    struct SceneMediumLightingResources {
        GraphImageHandle transmittance;
        GraphImageHandle cloudOpticalDepth;
        GraphImageHandle atmosphereIncident;
        GraphImageHandle cloudScattering;
    };

    struct SceneMediumRenderQuality {
        uint32_t resolutionDivisor           = 1;
        float    continuityRelativeTolerance = 0.02f;
        float    depthRelativeTolerance      = 0.04f;
        float    opticalDepthTolerance       = 0.01f;
    };

    inline constexpr SceneExtensionTypeId SCENE_MEDIUM_PROVIDER_INTERFACE = MakeSceneExtensionTypeId("sky::aurora::ISceneMediumProvider");

    // Pipeline-side medium provider contract queried via ISceneRenderExtension::QueryExtensionInterface without RTTI.
    class ISceneMediumProvider {
    public:
        virtual ~ISceneMediumProvider() = default;
        virtual std::variant<RendererError, std::optional<SceneHeightFog>> DescribeMedium(const FrameExtensionPayload &) const = 0;
    };

    inline const ISceneMediumProvider *AsSceneMediumProvider(const ISceneRenderExtension &extension) noexcept
    {
        return static_cast<const ISceneMediumProvider *>(extension.QueryExtensionInterface(SCENE_MEDIUM_PROVIDER_INTERFACE));
    }

    using PackedSceneMedium = std::array<Vector4, SCENE_MEDIUM_VECTOR_COUNT>;

    PackedSceneMedium            PackSceneMedium(const SceneHeightFog &);
    std::optional<RendererError> ValidateSceneHeightFog(const SceneHeightFog &);
    // Cosine-weighted upper-sky radiance; renderer-derived, with no cloud or ground-bounce feedback.
    Vector3 EvaluateSceneSkyRadiance(const SceneHeightFog &, const Vector3 &position);
    // Requires a validated medium and finite endpoints in world meters.
    float HeightFogTransmittance(const SceneHeightFog &, const Vector3 &camera, const Vector3 &point);
} // namespace sky::aurora
