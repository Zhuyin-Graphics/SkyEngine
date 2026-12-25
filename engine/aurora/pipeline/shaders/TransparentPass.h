#pragma once

#include <aurora/shader/SharedShader.h>

// viewProjection: native clip space for VSMain; uvViewProjection/invViewProjection: Y-normalized top-left UV NDC.
// cameraPosition.w=reverseDepth, screenParams=(w,h,1/w,1/h), projParams=(p[10],p[11],p[14],p[15]).
#define AURORA_TRANSPARENT_PASS_FIELDS(F, A, T)                                                                                                      \
    F(T, MAT4, viewProjection)                                                                                                                       \
    F(T, MAT4, uvViewProjection)                                                                                                                     \
    F(T, MAT4, invViewProjection)                                                                                                                    \
    F(T, FLOAT4, cameraPosition)                                                                                                                     \
    F(T, FLOAT4, screenParams)                                                                                                                       \
    F(T, FLOAT4, projParams)

// Independent Pass Set 1 bindings (0..3) for transparent and refractive materials.
// Shaders sample D32 gSceneDepth with GlobalBlock's gPointClampSampler (NEAREST) for cross-backend compatibility.
#define AURORA_TRANSPARENT_PASS_RESOURCES(R)                                                                                                         \
    R(UNIFORM, TransparentPassParams, gTransparentPass, 1, 0, AURORA_TRANSPARENT_PASS_FIELDS)                                                        \
    R(TEXTURE, TEXTURE2D, FLOAT4, gSceneColor, 1, 1)                                                                                                 \
    R(TEXTURE, TEXTURE2D, FLOAT, gSceneDepth, 1, 2)                                                                                                  \
    R(SAMPLER, REGULAR, gSceneColorSampler, 1, 3)

AURORA_SHADER_PASS(sky::aurora::shared, TransparentPass, AURORA_TRANSPARENT_PASS_RESOURCES)

#undef AURORA_TRANSPARENT_PASS_RESOURCES
#undef AURORA_TRANSPARENT_PASS_FIELDS
