#include <aurora/pipeline/MotionPass.slangh>
#include <aurora/materials/DrawPushConstants.slangh>
#include <aurora/pipeline/PreviousSkin.slangh>
#include <aurora/pipeline/MaterialBlock.slangh>
#if SKINNED
#include <aurora/materials/Skinning.slangh>
#endif
#if INSTANCED
#include <aurora/materials/Instancing.slangh>
#include <aurora/pipeline/PreviousInstanceBatch.slangh>
#endif

struct MotionVertex {
    float4 position : SV_Position;
    float4 current : TEXCOORD0;
    float4 previous : TEXCOORD1;
    float previousDepth : TEXCOORD2;
};

#if SKINNED
MotionVertex VSMain(float3 position : POSITION, uint4 joints : JOINTS, float4 weights : WEIGHTS)
#elif INSTANCED
MotionVertex VSMain(float3 position : POSITION, uint instanceId : SV_InstanceID)
#else
MotionVertex VSMain(float3 position : POSITION)
#endif
{
    float3 previous = position;
#if SKINNED
    uint prevMatrixOffset = LoadSceneObjectPrevAuxOffset(gDrawPush.objectIndex);
    previous = 0;
    for (uint i = 0; i < 4; ++i) {
        uint base = (prevMatrixOffset + joints[i] * 2u) * 4u;
        float4x4 matrix = transpose(float4x4(gPreviousPalette[base], gPreviousPalette[base + 1],
                                            gPreviousPalette[base + 2], gPreviousPalette[base + 3]));
        previous += mul(matrix, float4(position, 1)).xyz * weights[i];
    }
    position = SkinPosition(position, joints, weights);
#endif
    float4x4 objectWorld     = LoadSceneObjectWorld(gDrawPush.objectIndex);
    float4x4 objectPrevWorld = LoadSceneObjectPrevWorld(gDrawPush.objectIndex);
#if INSTANCED
    float4x4 instanceTransform = InstanceMatrix(instanceId);
    uint prevBase = (LoadSceneObjectPrevAuxOffset(gDrawPush.objectIndex) + instanceId) * 4u;
    float4x4 prevInstanceTransform = transpose(float4x4(
        gPreviousInstanceTransforms[prevBase], gPreviousInstanceTransforms[prevBase + 1],
        gPreviousInstanceTransforms[prevBase + 2], gPreviousInstanceTransforms[prevBase + 3]));
    float4 world = mul(objectWorld, mul(instanceTransform, float4(position, 1)));
    float4 oldWorld = mul(objectPrevWorld, mul(prevInstanceTransform, float4(previous, 1)));
#else
    float4 world = mul(objectWorld, float4(position, 1));
    float4 oldWorld = mul(objectPrevWorld, float4(previous, 1));
#endif
    MotionVertex result;
    result.position = mul(gMotionPass.rasterViewProjection, world);
    result.current = mul(gMotionPass.viewProjection, world);
    result.previous = mul(gMotionPass.previousViewProjection, oldWorld);
    // Preserve signed depth while interpolating triangles across the previous camera plane.
    result.previousDepth = mul(gMotionPass.previousView, oldWorld).z;
    return result;
}

float4 FSMain(MotionVertex input) : SV_Target
{
    if (!DrawMotionValid() || input.current.w <= 0 || input.previous.w <= 0 ||
        input.previous.z < 0 || input.previous.z > input.previous.w ||
        !all(isfinite(input.current)) || !all(isfinite(input.previous)) || !all(isfinite(input.previousDepth))) return 0;
    float2 current = input.current.xy / input.current.w * float2(.5, -.5) + .5;
    float2 previous = input.previous.xy / input.previous.w * float2(.5, -.5) + .5;
    return float4(previous - current, abs(input.previousDepth), 1);
}
