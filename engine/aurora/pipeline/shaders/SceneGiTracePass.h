#pragma once

#include <aurora/shader/SharedShader.h>

// Producer-only GI BVH, ray trace, and VCT voxelization/filtering inputs in independent pass Set 1.
#define AURORA_SCENE_GI_TRACE_RESOURCES(R)                                                                                                           \
    R(STRUCTURED, FLOAT4, gGiNodes, 1, 0)                                                                                                            \
    R(STRUCTURED, FLOAT4, gGiTriangles, 1, 1)                                                                                                        \
    R(STRUCTURED, FLOAT4, gGiInstances, 1, 2)                                                                                                        \
    R(TEXTURE, TEXTURE2D, FLOAT4, gGiRays, 1, 3)                                                                                                     \
    R(TEXTURE, TEXTURE2D, FLOAT4, gVctSource, 1, 4)                                                                                                  \
    R(STRUCTURED, FLOAT4, gVctTransforms, 1, 5)

AURORA_SHADER_PASS(sky::aurora::shared, SceneGiTracePass, AURORA_SCENE_GI_TRACE_RESOURCES)

#undef AURORA_SCENE_GI_TRACE_RESOURCES
