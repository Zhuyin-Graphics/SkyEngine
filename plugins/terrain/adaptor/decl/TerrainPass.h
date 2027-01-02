//
// Created on 2026/12/21.
//

#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_TERRAIN_CLIPMAP_FIELDS(F, A, T)                                                                                                       \
    F(T, MAT4, viewProjection)                                                                                                                       \
    F(T, FLOAT4, cameraPosition)                                                                                                                     \
    F(T, FLOAT4, terrainOrigin)                                                                                                                      \
    F(T, FLOAT4, gridParams)                                                                                                                         \
    F(T, FLOAT4, atlasParams)                                                                                                                        \
    F(T, FLOAT4, morphParams)                                                                                                                        \
    F(T, FLOAT4, sunDirection)                                                                                                                       \
    F(T, FLOAT4, sunColor)                                                                                                                           \
    F(T, FLOAT4, medium)                                                                                                                             \
    F(T, FLOAT4, mediumColor)                                                                                                                        \
    F(T, FLOAT4, exposure)                                                                                                                           \
    A(T, FLOAT4, layerColors, 4)

#define AURORA_TERRAIN_CLIPMAP_RESOURCES(R)                                                                                                          \
    R(UNIFORM, TerrainPassParams, gTerrain, 1, 0, AURORA_TERRAIN_CLIPMAP_FIELDS)                                                                     \
    R(TEXTURE, TEXTURE2D_ARRAY, FLOAT, gHeightAtlas, 1, 1)                                                                                           \
    R(TEXTURE, TEXTURE2D_ARRAY, FLOAT4, gSplatAtlas, 1, 2)                                                                                           \
    R(SAMPLER, REGULAR, gSplatSampler, 1, 3)                                                                                                         \
    R(STRUCTURED, FLOAT4, gVisibleBlocks, 1, 4)                                                                                                      \
    R(STRUCTURED, FLOAT4, gTileTable, 1, 5)

AURORA_SHADER_PASS(sky::terrain::shared, TerrainClipmapPass, AURORA_TERRAIN_CLIPMAP_RESOURCES)

#undef AURORA_TERRAIN_CLIPMAP_RESOURCES
#undef AURORA_TERRAIN_CLIPMAP_FIELDS
