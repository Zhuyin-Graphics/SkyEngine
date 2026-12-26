#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_GTAO_PASS_FIELDS(F, A, T)                                                                                                             \
    F(T, MAT4, projection)                                                                                                                           \
    F(T, MAT4, inverseProjection)                                                                                                                    \
    F(T, FLOAT4, viewport)                                                                                                                           \
    F(T, FLOAT4, params)                                                                                                                             \
    F(T, FLOAT4, sampling)                                                                                                                           \
    F(T, FLOAT4, sunContact)

#define AURORA_GTAO_PASS_RESOURCES(R)                                                                                                                \
    R(UNIFORM, GtaoParams, gGtao, 1, 0, AURORA_GTAO_PASS_FIELDS)                                                                                     \
    R(TEXTURE, TEXTURE2D, FLOAT, gGtaoDepth, 1, 1)                                                                                                   \
    R(TEXTURE, TEXTURE2D, FLOAT4, gGtaoAo, 1, 2)

AURORA_SHADER_PASS(sky::aurora::shared, GtaoPass, AURORA_GTAO_PASS_RESOURCES)

#undef AURORA_GTAO_PASS_RESOURCES
#undef AURORA_GTAO_PASS_FIELDS
