#include <aurora/pipeline/GlobalBlock.slangh>
#include <aurora/pipeline/OpaquePass.slangh>
#include <aurora/materials/DrawPushConstants.slangh>
#include <aurora/pipeline/MaterialBlock.slangh>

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
    return mul(gOpaquePass.viewProjection, mul(drawWorld, float4(position, 1)));
}

float4 FSMain() : SV_Target
{
    float preExp = gGlobal.exposureParams.x > 0.0 ? gGlobal.exposureParams.x : 1.0;
    return float4(min(max(gMaterial.tint.rgb * preExp, 0.0), 65000.0), gMaterial.tint.a);
}
