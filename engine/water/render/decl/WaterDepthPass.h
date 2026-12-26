//
// Created on 2026/12/17.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_DEPTH_FIELDS(F, A, T)                                                                                                                \
    F(T, MAT4, viewProjection)                                                                                                                     \
    F(T, MAT4, inverseViewProjection)                                                                                                              \
    F(T, MAT4, modelMatrix)                                                                                                                        \
    F(T, MAT4, normalMatrix)                                                                                                                       \
    F(T, FLOAT4, camera)                                                                                                                           \
    F(T, FLOAT4, display)                                                                                                                          \
    F(T, FLOAT4, depthPolicy)                                                                                                                      \
    F(T, FLOAT4, surfaceLevel)                                                                                                                     \
    F(T, FLOAT4, windAndTime)                                                                                                                      \
    F(T, FLOAT4, bodyParams)                                                                                                                       \
    F(T, FLOAT4, flowParams)                                                                                                                       \
    F(T, FLOAT4, cascadeParams)                                                                                                                    \
    F(T, FLOAT4, waveletParams)                                                                                                                    \
    F(T, FLOAT4, whirlpoolParams)                                                                                                                  \
    F(T, FLOAT4, whirlpoolMotionAndBreaking)                                                                                                       \
    F(T, FLOAT4, proceduralMisc)                                                                                                                   \
    F(T, FLOAT4, lakeRippleOrWaterfall)                                                                                                            \
    F(T, FLOAT4, bodyMeta)                                                                                                                         \
    F(T, FLOAT4, waveSteepness)                                                                                                                    \
    F(T, FLOAT4, fftCascadeInvLengths)                                                                                                             \
    A(T, FLOAT4, waveDirections, 4)                                                                                                                \
    A(T, FLOAT4, waveParams, 4)                                                                                                                    \
    A(T, FLOAT4, impulseOrigins, 4)                                                                                                                \
    A(T, FLOAT4, impulseParams, 4)                                                                                                                 \
    F(T, FLOAT4, anomalyMeta)                                                                                                                      \
    A(T, FLOAT4, whirlpoolGeom, 4)                                                                                                                 \
    A(T, FLOAT4, whirlpoolSeamAndSpeed, 4)                                                                                                         \
    A(T, FLOAT4, whirlpoolSpiralAndFlags, 4)                                                                                                       \
    A(T, FLOAT4, whirlpoolFoamAndSeed, 4)                                                                                                          \
    A(T, FLOAT4, breakingPosAndDir, 8)                                                                                                             \
    A(T, FLOAT4, breakingShape, 8)                                                                                                                 \
    A(T, FLOAT4, breakingTiming, 8)                                                                                                                \
    A(T, FLOAT4, breakingFoamAndSpray, 8)

#define WATER_DEPTH_RESOURCES(R)                                                                                                                   \
    R(UNIFORM, WaterDepthParams, gWaterDepthParams, 1, 0, WATER_DEPTH_FIELDS)                                                                      \
    R(TEXTURE, TEXTURE2D, FLOAT, gSceneDepth, 1, 1)                                                                                                \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFlowMap, 1, 2)                                                                                                  \
    R(SAMPLER, REGULAR, gFlowSampler, 1, 3)                                                                                                        \
    R(SAMPLER, REGULAR, gDepthSampler, 1, 4)                                                                                                       \
    R(TEXTURE, TEXTURE2D, FLOAT4, gDetailTex, 1, 5)                                                                                                \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDisp0, 1, 6)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDisp1, 1, 7)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDisp2, 1, 8)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDeriv0, 1, 9)                                                                                                \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDeriv1, 1, 10)                                                                                               \
    R(TEXTURE, TEXTURE2D, FLOAT4, gFftDeriv2, 1, 11)

AURORA_SHADER_PASS(sky::water::shared, WaterDepthPass, WATER_DEPTH_RESOURCES)

#undef WATER_DEPTH_RESOURCES
#undef WATER_DEPTH_FIELDS
