//
// Created on 2026/12/22.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_VEGETATION_CULL_FIELDS(F, A, T)                                                                                                       \
    A(T, FLOAT4, frustumPlanes, 6)                                                                                                                   \
    F(T, FLOAT4, cameraPosHeight)                                                                                                                    \
    F(T, FLOAT4, cullCounts)                                                                                                                         \
    F(T, FLOAT4, tierParams)

#define AURORA_VEGETATION_CULL_RESOURCES(R)                                                                                                          \
    R(UNIFORM, VegetationCullParams, gCull, 0, 0, AURORA_VEGETATION_CULL_FIELDS)                                                                     \
    R(STRUCTURED, FLOAT4, gCandidateInstances, 0, 1)                                                                                                 \
    R(RW_STRUCTURED, FLOAT4, gVisibleNearInstances, 0, 2)                                                                                            \
    R(RW_STRUCTURED, FLOAT4, gVisibleFarInstances, 0, 3)                                                                                             \
    R(RW_STRUCTURED, UINT, gIndirectArgs, 0, 4)

AURORA_SHADER_PASS(sky::vegetation::shared, VegetationCullPass, AURORA_VEGETATION_CULL_RESOURCES)

#undef AURORA_VEGETATION_CULL_RESOURCES
#undef AURORA_VEGETATION_CULL_FIELDS
