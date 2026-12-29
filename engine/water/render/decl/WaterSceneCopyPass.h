//
// Created on 2026/12/18.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_SCENE_COPY_FIELDS(F, A, T)                                                                                                           \
    F(T, FLOAT4, depthPolicy)                                                                                                                      \
    F(T, FLOAT4, dstInvExtent)

#define WATER_SCENE_COPY_RESOURCES(R)                                                                                                              \
    R(TEXTURE, TEXTURE2D, FLOAT4, gSourceColor, 1, 0)                                                                                              \
    R(SAMPLER, REGULAR, gSourceSampler, 1, 1)                                                                                                      \
    R(UNIFORM, WaterSceneCopyParams, gCopyParams, 1, 2, WATER_SCENE_COPY_FIELDS)                                                                   \
    R(TEXTURE, TEXTURE2D, FLOAT, gSceneDepth, 1, 3)                                                                                                \
    R(SAMPLER, REGULAR, gDepthSampler, 1, 4)

AURORA_SHADER_PASS(sky::water::shared, WaterSceneCopyPass, WATER_SCENE_COPY_RESOURCES)

#undef WATER_SCENE_COPY_RESOURCES
#undef WATER_SCENE_COPY_FIELDS
