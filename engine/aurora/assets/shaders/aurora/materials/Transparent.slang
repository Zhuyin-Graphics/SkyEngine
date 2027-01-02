#include <aurora/pipeline/GlobalBlock.slangh>
#include <aurora/pipeline/TransparentPass.slangh>
#include <aurora/materials/DrawPushConstants.slangh>
#include <aurora/pipeline/MaterialBlock.slangh>
#include <aurora/pipeline/SceneLightingPass.slangh>
#include <aurora/pipeline/SceneEnvironmentPass.slangh>
#define AURORA_MEDIUM_TRANSMITTANCE_TEXTURE gMediumTransmittance
#define AURORA_MEDIUM_CLOUD_OPTICAL_TEXTURE gCloudOpticalDepth
#include <aurora/MediumTransport.slang>
#include <aurora/materials/SurfaceLighting.slang>
#include <aurora/materials/ShadowSampling.slang>
#if !AURORA_MOBILE_PROFILE
#include <aurora/pipeline/SceneGiCommon.slang>
#endif
#include <aurora/materials/LitShading.slang>
#if SKINNED
#include <aurora/materials/Skinning.slangh>
#endif
#if INSTANCED
#include <aurora/materials/Instancing.slangh>
#endif

struct SceneVarying
{
    float4 position : SV_Position;
    float3 worldPosition : TEXCOORD0;
#if SKINNED
    float3 worldNormal : TEXCOORD1;
#endif
};

#if SKINNED
SceneVarying VSMain(float3 position : POSITION, float3 normal : NORMAL, uint4 joints : JOINTS, float4 weights : WEIGHTS)
#elif INSTANCED
SceneVarying VSMain(float3 position : POSITION, uint instanceId : SV_InstanceID)
#else
SceneVarying VSMain(float3 position : POSITION)
#endif
{
    SceneVarying result;
    float4x4 objectWorld = LoadSceneObjectWorld(gDrawPush.objectIndex);
#if INSTANCED
    float4x4 drawWorld = mul(objectWorld, InstanceMatrix(instanceId));
#else
    float4x4 drawWorld = objectWorld;
#endif
#if SKINNED
    position = SkinPosition(position, joints, weights);
    float3 localNormal = SkinNormal(normal, joints, weights);
    float3x3 linearWorld = (float3x3)drawWorld;
    float3x3 cofactor = float3x3(cross(linearWorld[1], linearWorld[2]), cross(linearWorld[2], linearWorld[0]), cross(linearWorld[0], linearWorld[1]));
    float3 cofactorNormal = mul(cofactor, localNormal) * (determinant(linearWorld) < 0 ? -1 : 1);
    result.worldNormal = SkinSafeDirection(cofactorNormal, localNormal);
#endif
    float4 world = mul(drawWorld, float4(position, 1));
    result.position = mul(gTransparentPass.viewProjection, world);
    result.worldPosition = world.xyz;
    return result;
}

float4 FSTransparent(SceneVarying input) : SV_Target
{
    float3 toEye = gTransparentPass.cameraPosition.xyz - input.worldPosition;
    float3 eye = toEye / max(length(toEye), 0.0001);
#if SKINNED
    float3 normal = SkinSafeDirection(input.worldNormal, float3(0, 1, 0));
#else
    float3 dCross = cross(ddx(input.worldPosition), ddy(input.worldPosition));
    float  dMax   = max(abs(dCross.x), max(abs(dCross.y), abs(dCross.z)));
    float3 normal = dMax > 1e-12 ? normalize(dCross / dMax) : float3(0.0, 1.0, 0.0);
#endif
    if (dot(normal, eye) < 0)
        normal = -normal;

    float4 shaded = ShadeLitSurfacePass(input.worldPosition, normal, input.position.xy,
                                        gTransparentPass.cameraPosition.xyz, gTransparentPass.viewProjection,
                                        gMaterial.tint, gMaterial.surface.x, gMaterial.surface.y, gMaterial.surface.z);
    // Physically motivated Schlick Fresnel boost for glass/water grazing angles.
    float NoV = saturate(dot(normal, eye));
    float fresnel = pow(1.0 - NoV, 5.0);
    float roughness = clamp(gMaterial.surface.x, SURFACE_MIN_ROUGHNESS, 1.0);
    float alpha = clamp(shaded.a + fresnel * (1.0 - shaded.a) * (1.0 - roughness), 0.0, 1.0);
    return float4(shaded.rgb, alpha);
}
