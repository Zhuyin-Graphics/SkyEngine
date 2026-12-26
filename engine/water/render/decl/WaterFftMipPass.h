//
// Created on 2026/12/19.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_FFT_MIP_RESOURCES(R)                                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gSrcMip0, 1, 0)                                                                                                  \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gDstMip1, 1, 1)                                                                                               \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gDstMip2, 1, 2)                                                                                               \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gDstMip3, 1, 3)                                                                                               \
    R(TEXTURE, RW_TEXTURE2D, FLOAT4, gDstMip4, 1, 4)

AURORA_SHADER_PASS(sky::water::shared, WaterFftMipPass, WATER_FFT_MIP_RESOURCES)

#undef WATER_FFT_MIP_RESOURCES
