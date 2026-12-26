//
// Created on 2026/11/26.
//

#pragma once

#include <aurora/renderer/RendererTypes.h>
#include <core/math/Vector3.h>
#include <cstdint>
#include <variant>

namespace sky::aurora {

    struct ShaderReflection;
    struct RenderMaterialData;

    struct SceneGiSurface {
        Vector3 albedo{0.f, 0.f, 0.f};
        float   opacity      = 1.f;
        float   translucency = 0.f;
        Vector3 emissive{0.f, 0.f, 0.f};
    };

    uint32_t                                    GetSceneMaterialResourceSet();
    bool                                        MatchesSceneSkinningPalette(const ShaderReflection &reflection, bool skeletal);
    bool                                        MatchesSceneInstanceBuffer(const ShaderReflection &reflection, bool instanced);
    bool                                        IsSceneGiTransparentOnly(const RenderMaterialData &material);
    std::variant<RendererError, SceneGiSurface> ResolveSceneGiSurface(const RenderMaterialData &material);
    std::variant<RendererError, Vector3>        ResolveSceneGiDiffuse(const RenderMaterialData &material);

} // namespace sky::aurora
