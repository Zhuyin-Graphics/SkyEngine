//
// Created on 2026/12/19.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_FFT_VERTICAL_FIELDS(F, A, T)                                                                                                         \
    F(T, FLOAT4, lambdas)                                                                                                                          \
    F(T, FLOAT4, foamBiases)

#define WATER_FFT_VERTICAL_RESOURCES(R)                                                                                                            \
    R(UNIFORM, WaterFftVerticalParams, gWaterFftVert, 1, 0, WATER_FFT_VERTICAL_FIELDS)                                                             \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftTemp0, 1, 1)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftTemp1, 1, 2)                                                                                                 \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftDisp0, 1, 3)                                                                                              \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftDisp1, 1, 4)                                                                                              \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftDisp2, 1, 5)                                                                                              \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftDeriv0, 1, 6)                                                                                             \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftDeriv1, 1, 7)                                                                                             \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gFftDeriv2, 1, 8)

AURORA_SHADER_PASS(sky::water::shared, WaterFftVerticalPass, WATER_FFT_VERTICAL_RESOURCES)

#undef WATER_FFT_VERTICAL_RESOURCES
#undef WATER_FFT_VERTICAL_FIELDS
