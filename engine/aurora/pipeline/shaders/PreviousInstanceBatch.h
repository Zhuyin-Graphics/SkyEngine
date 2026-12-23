#pragma once

#include <aurora/shader/SharedShader.h>

#define AURORA_PREVIOUS_INSTANCE_BATCH_RESOURCES(R) R(STRUCTURED, FLOAT4, gPreviousInstanceTransforms, 3, 6)

AURORA_SHADER_PASS(sky::aurora::shared, PreviousInstanceBatch, AURORA_PREVIOUS_INSTANCE_BATCH_RESOURCES)

#undef AURORA_PREVIOUS_INSTANCE_BATCH_RESOURCES
