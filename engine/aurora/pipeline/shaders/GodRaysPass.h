#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_GODRAYS_PASS_FIELDS(F, A, T)                                                                                                          \
    F(T, MAT4, inverseViewProjection)                                                                                                                \
    F(T, MAT4, shadowViewProjection0)                                                                                                                \
    F(T, MAT4, shadowViewProjection1)                                                                                                                \
    F(T, MAT4, shadowViewProjection2)                                                                                                                \
    F(T, MAT4, shadowViewProjection3)                                                                                                                \
    F(T, FLOAT4, cameraPosition)                                                                                                                     \
    F(T, FLOAT4, viewport)                                                                                                                           \
    F(T, FLOAT4, sunDirection)                                                                                                                       \
    F(T, FLOAT4, sunColor)                                                                                                                           \
    F(T, FLOAT4, volumeParams)                                                                                                                       \
    F(T, FLOAT4, tuning)                                                                                                                             \
    F(T, FLOAT4, shadowCascadeSplits)                                                                                                                \
    F(T, FLOAT4, shadowCameraForward)                                                                                                                \
    F(T, FLOAT4, shadowControl)

#define AURORA_GODRAYS_PASS_RESOURCES(R)                                                                                                             \
    R(UNIFORM, GodRaysParams, gGodRays, 1, 0, AURORA_GODRAYS_PASS_FIELDS)                                                                            \
    R(TEXTURE, TEXTURE2D, FLOAT, gGodRaysDepth, 1, 1)                                                                                                \
    R(TEXTURE, TEXTURE2D_ARRAY, FLOAT, gGodRaysShadow, 1, 2)                                                                                         \
    R(SAMPLER, REGULAR, gGodRaysShadowSampler, 1, 3)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gGodRaysShafts, 1, 4)

AURORA_SHADER_PASS(sky::aurora::shared, GodRaysPass, AURORA_GODRAYS_PASS_RESOURCES)

#undef AURORA_GODRAYS_PASS_RESOURCES
#undef AURORA_GODRAYS_PASS_FIELDS
