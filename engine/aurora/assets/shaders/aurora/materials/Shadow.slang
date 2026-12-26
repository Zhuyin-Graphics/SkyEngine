#include <aurora/pipeline/ShadowPass.slangh>
#include <aurora/pipeline/SceneBatch.slangh>
#include <aurora/pipeline/PbrMaterialBlock.slangh>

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
#if INSTANCED
    float4x4 drawWorld = mul(gSceneBatch.world, InstanceMatrix(instanceId));
#else
    float4x4 drawWorld = gSceneBatch.world;
#endif
    float4 clipPos = mul(gShadowPass.lightViewProjection, mul(drawWorld, float4(position, 1)));
    // Pancake casters behind the orthographic light near plane onto z=0 to avoid shadow holes.
    if (gShadowPass.shadowDepthParams.x > 0.5)
        clipPos.z = max(clipPos.z, 0.0);
    return clipPos;
}
void FSMain() {}

struct ShadowAlphaVarying
{
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
};

#if SKINNED
ShadowAlphaVarying VSMainAlphaTest(float3 position : POSITION, float2 uv : TEXCOORD0, uint4 joints : JOINTS, float4 weights : WEIGHTS)
#elif INSTANCED
ShadowAlphaVarying VSMainAlphaTest(float3 position : POSITION, float2 uv : TEXCOORD0, uint instanceId : SV_InstanceID)
#else
ShadowAlphaVarying VSMainAlphaTest(float3 position : POSITION, float2 uv : TEXCOORD0)
#endif
{
    ShadowAlphaVarying result;
#if SKINNED
    position = SkinPosition(position, joints, weights);
#endif
#if INSTANCED
    float4x4 drawWorld = mul(gSceneBatch.world, InstanceMatrix(instanceId));
#else
    float4x4 drawWorld = gSceneBatch.world;
#endif
    float4 clipPos = mul(gShadowPass.lightViewProjection, mul(drawWorld, float4(position, 1)));
    if (gShadowPass.shadowDepthParams.x > 0.5)
        clipPos.z = max(clipPos.z, 0.0);
    result.position = clipPos;
    result.uv = uv * max(gPbrMaterial.uvAndDetail.xy, float2(1e-4, 1e-4));
    return result;
}

void FSMainAlphaTest(ShadowAlphaVarying input)
{
    float alphaCutoff = gPbrMaterial.uvAndDetail.z;
    if (alphaCutoff > 0.001) {
        float alpha = gPbrMaterial.mapFlags.x > 0.5 ? gBaseColorMap.Sample(gPbrSampler, input.uv).a : 1.0;
        if (alpha * gPbrMaterial.baseColorFactor.a < alphaCutoff)
            discard;
    }
}
