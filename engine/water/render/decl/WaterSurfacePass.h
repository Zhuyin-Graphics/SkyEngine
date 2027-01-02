//
// Created on 2026/12/17.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define WATER_SURFACE_FIELDS(F, A, T)                                                                                                                \
    F(T, MAT4, viewProjection)                                                                                                                       \
    F(T, MAT4, inverseViewProjection)                                                                                                                \
    F(T, FLOAT4, camera)                                                                                                                             \
    F(T, FLOAT4, display)                                                                                                                            \
    F(T, FLOAT4, depthPolicy)                                                                                                                        \
    F(T, FLOAT4, scattering)                                                                                                                         \
    F(T, FLOAT4, absorption)                                                                                                                         \
    F(T, FLOAT4, reflectionRefraction)                                                                                                               \
    F(T, FLOAT4, foamParams)                                                                                                                         \
    F(T, FLOAT4, debugAndMisc)                                                                                                                       \
    F(T, FLOAT4, sunDirectionAndIntensity)                                                                                                           \
    F(T, FLOAT4, sunColorAndHasSceneColor)                                                                                                           \
    F(T, FLOAT4, skyZenithAndAmbient)                                                                                                                \
    F(T, FLOAT4, skyHorizonAndTime)                                                                                                                  \
    F(T, FLOAT4, exposure)                                                                                                                           \
    A(T, FLOAT4, bodyScattering, 8)                                                                                                                  \
    A(T, FLOAT4, bodyShallowAndAbsorb, 8)                                                                                                            \
    A(T, FLOAT4, bodySubsurfaceAndClarity, 8)                                                                                                        \
    A(T, FLOAT4, bodyReflectionRefraction, 8)                                                                                                        \
    A(T, FLOAT4, bodyFoamAndRoughness, 8)

#define WATER_SURFACE_RESOURCES(R)                                                                                                                   \
    R(UNIFORM, WaterSurfaceParams, gWaterSurface, 1, 0, WATER_SURFACE_FIELDS)                                                                        \
    R(TEXTURE, TEXTURE2D, FLOAT, gSceneDepth, 1, 1)                                                                                                  \
    R(TEXTURE, TEXTURE2D, FLOAT4, gSceneColor, 1, 5)                                                                                                 \
    R(SAMPLER, REGULAR, gSceneColorSampler, 1, 6)                                                                                                    \
    R(SAMPLER, REGULAR, gDepthSampler, 1, 7)                                                                                                         \
    R(TEXTURE, TEXTURE2D, FLOAT4, gDetailTex, 1, 8)                                                                                                  \
    R(SAMPLER, REGULAR, gDetailSampler, 1, 9)

AURORA_SHADER_PASS(sky::water::shared, WaterSurfacePass, WATER_SURFACE_RESOURCES)

#undef WATER_SURFACE_RESOURCES
#undef WATER_SURFACE_FIELDS
