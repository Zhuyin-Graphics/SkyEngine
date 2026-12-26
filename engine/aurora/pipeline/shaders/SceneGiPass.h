//
// Created on 2026/11/28.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_SCENE_GI_FIELDS(F, A, T)                                                                                                              \
    F(T, FLOAT4, originSpacing)                                                                                                                      \
    F(T, FLOAT4, countsDistance)                                                                                                                     \
    F(T, FLOAT4, controls)                                                                                                                           \
    F(T, FLOAT4, update)                                                                                                                             \
    F(T, FLOAT4, trace)                                                                                                                              \
    F(T, FLOAT4, lightCount)                                                                                                                         \
    F(T, FLOAT4, vct)                                                                                                                                \
    F(T, FLOAT4, vctExtent)                                                                                                                          \
    F(T, FLOAT4, vctTracing)                                                                                                                         \
    F(T, FLOAT4, vctAtlas)                                                                                                                           \
    A(T, FLOAT4, positions, 8)                                                                                                                       \
    A(T, FLOAT4, directions, 8)                                                                                                                      \
    A(T, FLOAT4, colors, 8)                                                                                                                          \
    A(T, FLOAT4, cones, 8)

// View-invariant Set 0 consumer GI bindings (bindings 15..19); producer BVH/ray inputs live in SceneGiTracePass (Set 1).
#define AURORA_SCENE_GI_RESOURCES(R)                                                                                                                 \
    R(UNIFORM, SceneGiParams, gSceneGi, 0, 15, AURORA_SCENE_GI_FIELDS)                                                                               \
    R(TEXTURE, TEXTURE2D, FLOAT4, gGiIrradiance, 0, 16)                                                                                              \
    R(TEXTURE, TEXTURE2D, FLOAT4, gGiDistance, 0, 17)                                                                                                \
    R(TEXTURE, TEXTURE2D, FLOAT4, gGiVctVolume, 0, 18)                                                                                               \
    R(SAMPLER, REGULAR, gGiSampler, 0, 19)

AURORA_SHADER_PASS(sky::aurora::shared, SceneGiPass, AURORA_SCENE_GI_RESOURCES)

#undef AURORA_SCENE_GI_RESOURCES
#undef AURORA_SCENE_GI_FIELDS
