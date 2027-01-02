//
// Created on 2026/12/22.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_VEGETATION_FOLIAGE_FIELDS(F, A, T)                                                                                                    \
    F(T, MAT4, viewProjection)                                                                                                                       \
    F(T, FLOAT4, cameraPosition)                                                                                                                     \
    F(T, FLOAT4, windDirStrength)                                                                                                                    \
    F(T, FLOAT4, windParams)                                                                                                                         \
    F(T, FLOAT4, tierParams)                                                                                                                         \
    F(T, FLOAT4, sunDirection)                                                                                                                       \
    F(T, FLOAT4, sunColor)                                                                                                                           \
    F(T, FLOAT4, medium)                                                                                                                             \
    F(T, FLOAT4, mediumColor)                                                                                                                        \
    F(T, FLOAT4, exposure)                                                                                                                           \
    A(T, FLOAT4, speciesBaseColor, 4)                                                                                                                \
    A(T, FLOAT4, speciesTipColor, 4)                                                                                                                 \
    A(T, FLOAT4, speciesDims, 4)                                                                                                                     \
    A(T, FLOAT4, interactors, 16)                                                                                                                    \
    A(T, FLOAT4, interactorStrengths, 4)

#define AURORA_VEGETATION_FOLIAGE_RESOURCES(R)                                                                                                       \
    R(UNIFORM, VegetationPassParams, gVegetation, 1, 0, AURORA_VEGETATION_FOLIAGE_FIELDS)                                                            \
    R(STRUCTURED, FLOAT4, gVisibleInstances, 1, 1)

AURORA_SHADER_PASS(sky::vegetation::shared, VegetationFoliagePass, AURORA_VEGETATION_FOLIAGE_RESOURCES)

#undef AURORA_VEGETATION_FOLIAGE_RESOURCES
#undef AURORA_VEGETATION_FOLIAGE_FIELDS
