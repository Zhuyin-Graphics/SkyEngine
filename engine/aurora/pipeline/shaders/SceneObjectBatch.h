#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_SCENE_OBJECT_BATCH_RESOURCES(R) R(STRUCTURED, FLOAT4, gSceneObjects, 3, 0)

AURORA_SHADER_PASS(sky::aurora::shared, SceneObjectBatch, AURORA_SCENE_OBJECT_BATCH_RESOURCES)

#undef AURORA_SCENE_OBJECT_BATCH_RESOURCES
