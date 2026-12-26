#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_TONE_MAP_PASS_FIELDS(F, A, T)                                                                                                         \
    F(T, UINT, mode)                                                                                                                                 \
    F(T, FLOAT4, display)                                                                                                                            \
    F(T, FLOAT4, gradeParams)                                                                                                                        \
    F(T, FLOAT4, gradeBalance)                                                                                                                       \
    F(T, FLOAT4, gradeShadows)                                                                                                                       \
    F(T, FLOAT4, gradeMidtones)                                                                                                                      \
    F(T, FLOAT4, gradeHighlights)

#define AURORA_TONE_MAP_PASS_RESOURCES(R)                                                                                                            \
    R(UNIFORM, ToneMapParams, gToneMap, 1, 0, AURORA_TONE_MAP_PASS_FIELDS)                                                                           \
    R(TEXTURE, TEXTURE2D, FLOAT4, gHdrColor, 1, 1)                                                                                                   \
    R(SAMPLER, REGULAR, gHdrSampler, 1, 2)

AURORA_SHADER_PASS(sky::aurora::shared, ToneMapPass, AURORA_TONE_MAP_PASS_RESOURCES)

#undef AURORA_TONE_MAP_PASS_RESOURCES
#undef AURORA_TONE_MAP_PASS_FIELDS
