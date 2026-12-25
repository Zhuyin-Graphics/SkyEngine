//
// Created on 2026/11/26.
//

#pragma once

#include <cstdint>

namespace sky::aurora {

    struct ShaderReflection;

    uint32_t GetSceneMaterialResourceSet();
    bool     MatchesSceneSkinningPalette(const ShaderReflection &reflection, bool skeletal);
    bool     MatchesSceneInstanceBuffer(const ShaderReflection &reflection, bool instanced);

} // namespace sky::aurora
