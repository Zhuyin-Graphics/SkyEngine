#pragma once

#include <aurora/pipeline/SceneMediumLayout.h>
#include <aurora/shader/SharedShader.h>

#define AURORA_SCENE_ENVIRONMENT_PASS_FIELDS(F, A, T)                                                                                                \
    F(T, FLOAT4, environment)                                                                                                                        \
    A(T, FLOAT4, medium, ::sky::aurora::SCENE_MEDIUM_VECTOR_COUNT)

// View-invariant Set 0 IBL and atmospheric medium LUTs (bindings 7..14).
#define AURORA_SCENE_ENVIRONMENT_PASS_RESOURCES(R)                                                                                                   \
    R(UNIFORM, SceneEnvironmentParams, gSceneEnvironment, 0, 7, AURORA_SCENE_ENVIRONMENT_PASS_FIELDS)                                                \
    R(TEXTURE, TEXTURE2D, FLOAT4, gDiffuseIrradiance, 0, 8)                                                                                          \
    R(TEXTURE, TEXTURE2D, FLOAT4, gSpecularEnvironment, 0, 9)                                                                                        \
    R(TEXTURE, TEXTURE2D, FLOAT4, gBrdfIntegration, 0, 10)                                                                                           \
    R(SAMPLER, REGULAR, gEnvironmentSampler, 0, 11)                                                                                                  \
    R(SAMPLER, REGULAR, gBrdfSampler, 0, 12)                                                                                                         \
    R(TEXTURE, TEXTURE2D, FLOAT4, gMediumTransmittance, 0, 13)                                                                                       \
    R(TEXTURE, TEXTURE2D, FLOAT4, gCloudOpticalDepth, 0, 14)

AURORA_SHADER_PASS(sky::aurora::shared, SceneEnvironmentPass, AURORA_SCENE_ENVIRONMENT_PASS_RESOURCES)

#undef AURORA_SCENE_ENVIRONMENT_PASS_RESOURCES
#undef AURORA_SCENE_ENVIRONMENT_PASS_FIELDS
