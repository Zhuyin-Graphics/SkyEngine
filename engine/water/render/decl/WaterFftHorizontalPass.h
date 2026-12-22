//
// Created on 2026/12/19.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_FFT_HORIZONTAL_FIELDS(F, A, T)                                                                                                       \
    F(T, FLOAT4, cascadeLengths)                                                                                                                   \
    F(T, FLOAT4, cascadeKMin)                                                                                                                      \
    F(T, FLOAT4, cascadeKMax)                                                                                                                      \
    F(T, FLOAT4, cascadeSeeds)                                                                                                                     \
    F(T, FLOAT4, cascadeAmpScales)                                                                                                                 \
    F(T, FLOAT4, cascadeDirAligns)                                                                                                                 \
    F(T, FLOAT4, cascadeWindXY01)                                                                                                                  \
    F(T, FLOAT4, cascadeWindXY2AndEnv)

#define WATER_FFT_HORIZONTAL_RESOURCES(R)                                                                                                          \
    R(UNIFORM, WaterFftHorizontalParams, gWaterFftHoriz, 1, 0, WATER_FFT_HORIZONTAL_FIELDS)                                                        \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftH0Out, 1, 1)                                                                                              \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftH0In, 1, 2)                                                                                                  \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftTemp0, 1, 3)                                                                                              \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftTemp1, 1, 4)

AURORA_SHADER_PASS(sky::water::shared, WaterFftHorizontalPass, WATER_FFT_HORIZONTAL_RESOURCES)

#undef WATER_FFT_HORIZONTAL_RESOURCES
#undef WATER_FFT_HORIZONTAL_FIELDS
