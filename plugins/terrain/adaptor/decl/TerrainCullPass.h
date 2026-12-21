//
// Created on 2026/12/21.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_TERRAIN_CULL_FIELDS(F, A, T)                                                                                                          \
    A(T, FLOAT4, frustumPlanes, 6)                                                                                                                   \
    F(T, FLOAT4, terrainOrigin)                                                                                                                      \
    F(T, FLOAT4, cullParams)                                                                                                                         \
    F(T, FLOAT4, lodParams)

#define AURORA_TERRAIN_CULL_RESOURCES(R)                                                                                                             \
    R(UNIFORM, TerrainCullParams, gCull, 0, 0, AURORA_TERRAIN_CULL_FIELDS)                                                                           \
    R(STRUCTURED, FLOAT4, gCandidateBlocks, 0, 1)                                                                                                    \
    R(STRUCTURED, FLOAT4, gTileTable, 0, 2)                                                                                                          \
    R(RW_STRUCTURED, FLOAT4, gVisibleBlocks, 0, 3)                                                                                                   \
    R(RW_STRUCTURED, UINT, gIndirectArgs, 0, 4)

AURORA_SHADER_PASS(sky::terrain::shared, TerrainCullPass, AURORA_TERRAIN_CULL_RESOURCES)

#undef AURORA_TERRAIN_CULL_RESOURCES
#undef AURORA_TERRAIN_CULL_FIELDS
