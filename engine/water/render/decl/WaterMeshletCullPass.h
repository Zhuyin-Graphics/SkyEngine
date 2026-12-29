//
// Created on 2026/12/22.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_MESHLET_CULL_FIELDS(F, A, T)                                                                                                         \
    F(T, MAT4, viewProjection)                                                                                                                     \
    A(T, FLOAT4, frustumPlanes, 6)                                                                                                                 \
    F(T, FLOAT4, cameraAndCounts)                                                                                                                  \
    F(T, FLOAT4, boundsAndSettings)                                                                                                                \
    F(T, FLOAT4, hizInfo)                                                                                                                          \
    F(T, FLOAT4, displayAndFft)                                                                                                                    \
    F(T, FLOAT4, indirectAndFlags)                                                                                                                 \
    A(T, FLOAT4, whirlpoolHoles, 4)                                                                                                                \
    A(T, FLOAT4, breakingHolesPosDir, 8)                                                                                                           \
    A(T, FLOAT4, breakingHolesExtents, 8)                                                                                                          \
    F(T, FLOAT4, anomalyHoleCounts)

#define WATER_MESHLET_CULL_RESOURCES(R)                                                                                                            \
    R(UNIFORM, WaterMeshletCullParams, gWaterMeshletParams, 1, 0, WATER_MESHLET_CULL_FIELDS)                                                       \
    R(STRUCTURED, FLOAT4, gSeedPatches, 1, 1)                                                                                                      \
    R(TEXTURE, TEXTURE2D, FLOAT, gHiZDepth, 1, 2)                                                                                                  \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDisp0, 1, 3)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDisp1, 1, 4)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDisp2, 1, 5)                                                                                                 \
    R(SAMPLER, REGULAR, gLinearSampler, 1, 6)

AURORA_SHADER_PASS(sky::water::shared, WaterMeshletCullPass, WATER_MESHLET_CULL_RESOURCES)

#undef WATER_MESHLET_CULL_RESOURCES
#undef WATER_MESHLET_CULL_FIELDS
