#include <aurora/pipeline/SelectionMaskPass.slangh>
#include <aurora/materials/DrawPushConstants.slangh>

#if SKINNED
#include <aurora/materials/Skinning.slangh>
float4 VSMain(float3 position : POSITION, uint4 joints : JOINTS, float4 weights : WEIGHTS) : SV_Position
#elif INSTANCED
#include <aurora/materials/Instancing.slangh>
float4 VSMain(float3 position : POSITION, uint instanceId : SV_InstanceID) : SV_Position
#else
float4 VSMain(float3 position : POSITION) : SV_Position
#endif
{
#if SKINNED
    position = SkinPosition(position, joints, weights);
#endif
    float4x4 objectWorld = LoadSceneObjectWorld(gDrawPush.objectIndex);
#if INSTANCED
    float4x4 drawWorld = mul(objectWorld, InstanceMatrix(instanceId));
#else
    float4x4 drawWorld = objectWorld;
#endif
    return mul(gSelectionMask.viewProjection, mul(drawWorld, float4(position, 1)));
}

float4 FSMain(float4 position : SV_Position) : SV_Target
{
    float depth = gSceneDepth.Load(int3(int2(position.xy), 0));
    float visible = (gSelectionMask.depthPolicy.x > .5 ? position.z >= depth - 0.000002 : position.z <= depth + 0.000002) ? 1.0 : 0.0;
    return float4(1, visible, 0, 1);
}
