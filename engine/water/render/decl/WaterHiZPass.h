//
// Created on 2026/12/22.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_HIZ_FIELDS(F, A, T)                                                                                                                  \
    F(T, FLOAT4, dimsAndMode)                                                                                                                      \
    F(T, FLOAT4, flags)

#define WATER_HIZ_RESOURCES(R)                                                                                                                     \
    R(UNIFORM, WaterHiZParams, gWaterHiZ, 1, 0, WATER_HIZ_FIELDS)                                                                                  \
    R(TEXTURE, TEXTURE2D, FLOAT, gSceneDepth, 1, 1)                                                                                                \
    R(TEXTURE, TEXTURE2D, FLOAT, gSrcMip0, 1, 2)                                                                                                   \
    R(TEXTURE, RW_TEXTURE2D, FLOAT, gDstMip0, 1, 3)                                                                                                \
    R(TEXTURE, RW_TEXTURE2D, FLOAT, gDstMip1, 1, 4)                                                                                                \
    R(TEXTURE, RW_TEXTURE2D, FLOAT, gDstMip2, 1, 5)                                                                                                \
    R(TEXTURE, RW_TEXTURE2D, FLOAT, gDstMip3, 1, 6)                                                                                                \
    R(TEXTURE, RW_TEXTURE2D, FLOAT, gDstMip4, 1, 7)                                                                                                \
    R(SAMPLER, REGULAR, gDepthSampler, 1, 8)

AURORA_SHADER_PASS(sky::water::shared, WaterHiZPass, WATER_HIZ_RESOURCES)

#undef WATER_HIZ_RESOURCES
#undef WATER_HIZ_FIELDS
