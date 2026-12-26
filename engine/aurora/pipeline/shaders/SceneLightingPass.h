#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_SCENE_LIGHTING_PASS_FIELDS(F, A, T)                                                                                                   \
    F(T, FLOAT4, lightCount)                                                                                                                         \
    A(T, FLOAT4, positions, 8)                                                                                                                       \
    A(T, FLOAT4, directions, 8)                                                                                                                      \
    A(T, FLOAT4, colors, 8)                                                                                                                          \
    A(T, FLOAT4, cones, 8)                                                                                                                           \
    F(T, MAT4, shadowViewProjection0)                                                                                                                \
    F(T, MAT4, shadowViewProjection1)                                                                                                                \
    F(T, MAT4, shadowViewProjection2)                                                                                                                \
    F(T, MAT4, shadowViewProjection3)                                                                                                                \
    F(T, FLOAT4, shadowCascadeSplits)                                                                                                                \
    F(T, FLOAT4, shadowCascadeTexelSizes)                                                                                                            \
    F(T, FLOAT4, shadowCascadeDepthRanges)                                                                                                           \
    F(T, FLOAT4, shadowControl)                                                                                                                      \
    F(T, FLOAT4, shadowParams)                                                                                                                       \
    F(T, FLOAT4, shadowCameraForward)                                                                                                                \
    F(T, FLOAT4, clusterGrid)                                                                                                                        \
    F(T, FLOAT4, clusterProjection)                                                                                                                  \
    F(T, MAT4, clusterView)

// View-invariant Set 0 lighting, clustered light lists, and CSM shadow atlas (bindings 2..6).
#define AURORA_SCENE_LIGHTING_PASS_RESOURCES(R)                                                                                                      \
    R(STRUCTURED, FLOAT4, gSceneLights, 0, 2)                                                                                                        \
    R(STRUCTURED, FLOAT4, gLightClusters, 0, 3)                                                                                                      \
    R(UNIFORM, SceneLightingParams, gSceneLighting, 0, 4, AURORA_SCENE_LIGHTING_PASS_FIELDS)                                                         \
    R(TEXTURE, TEXTURE2D_ARRAY, FLOAT, gShadowImage, 0, 5)                                                                                           \
    R(SAMPLER, REGULAR, gShadowSampler, 0, 6)

AURORA_SHADER_PASS(sky::aurora::shared, SceneLightingPass, AURORA_SCENE_LIGHTING_PASS_RESOURCES)

#undef AURORA_SCENE_LIGHTING_PASS_RESOURCES
#undef AURORA_SCENE_LIGHTING_PASS_FIELDS
