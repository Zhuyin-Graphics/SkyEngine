#include <aurora/pipeline/GlobalBlock.slangh>
#include <aurora/pipeline/OpaquePass.slangh>
#include <aurora/pipeline/SceneBatch.slangh>
#include <aurora/pipeline/PbrMaterialBlock.slangh>
#include <aurora/pipeline/SceneLightingPass.slangh>
#include <aurora/pipeline/SceneSurfaceBatch.slangh>
#include <aurora/pipeline/SceneEnvironmentPass.slangh>
#define AURORA_MEDIUM_TRANSMITTANCE_TEXTURE gMediumTransmittance
#define AURORA_MEDIUM_CLOUD_OPTICAL_TEXTURE gCloudOpticalDepth
#include <aurora/MediumTransport.slang>
#include <aurora/materials/SurfaceLighting.slang>
#include <aurora/materials/ShadowSampling.slang>
#include <aurora/pipeline/SceneGiCommon.slang>
#if SKINNED
#include <aurora/materials/Skinning.slangh>
#endif
#if INSTANCED
#include <aurora/materials/Instancing.slangh>
#endif

struct PbrVarying
{
    float4 position      : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal   : TEXCOORD1;
    float4 worldTangent  : TEXCOORD2;
    float2 uv            : TEXCOORD3;
};

#if SKINNED
PbrVarying VSMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv : TEXCOORD0, uint4 joints : JOINTS, float4 weights : WEIGHTS)
#elif INSTANCED
PbrVarying VSMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv : TEXCOORD0, uint instanceId : SV_InstanceID)
#else
PbrVarying VSMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv : TEXCOORD0)
#endif
{
    PbrVarying result;
#if INSTANCED
    float4x4 drawWorld = mul(gSceneBatch.world, InstanceMatrix(instanceId));
#else
    float4x4 drawWorld = gSceneBatch.world;
#endif
    float3 localPos = position;
    float3 localNormal = normal;
    float3 localTangent = tangent.xyz;
#if SKINNED
    localPos = SkinPosition(position, joints, weights);
    localNormal = SkinNormal(normal, joints, weights);
    localTangent = SkinNormal(tangent.xyz, joints, weights);
#endif
    float3x3 linearWorld = (float3x3)drawWorld;
    float3x3 cofactor = float3x3(
        cross(linearWorld[1], linearWorld[2]),
        cross(linearWorld[2], linearWorld[0]),
        cross(linearWorld[0], linearWorld[1]));
    float detSign = determinant(linearWorld) < 0.0 ? -1.0 : 1.0;
    float3 wNormal = mul(cofactor, localNormal) * detSign;
    float nLen = length(wNormal);
    result.worldNormal = nLen > 1e-5 ? (wNormal / nLen) : float3(0.0, 1.0, 0.0);

    float3 wTangent = mul(linearWorld, localTangent);
    float tLen = length(wTangent);
    result.worldTangent = float4(tLen > 1e-5 ? (wTangent / tLen) : float3(1.0, 0.0, 0.0), tangent.w < 0.0 ? -1.0 : 1.0);

    float4 world = mul(drawWorld, float4(localPos, 1.0));
    result.position = mul(gOpaquePass.viewProjection, world);
    result.worldPosition = world.xyz;
    result.uv = uv * max(gPbrMaterial.uvAndDetail.xy, float2(1e-4, 1e-4));
    return result;
}

float PbrHash21(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float PbrValueNoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = PbrHash21(i);
    float b = PbrHash21(i + float2(1.0, 0.0));
    float c = PbrHash21(i + float2(0.0, 1.0));
    float d = PbrHash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

float2 PbrEnvironmentUv(float3 direction)
{
    return float2(atan2(direction.z, direction.x) / (2.0 * 3.14159265) + 0.5, acos(clamp(direction.y, -1.0, 1.0)) / 3.14159265);
}

float3 EvaluatePbrLight(uint lightIndex, float4 posRange, float4 dirKind, float4 colorIntensity, float4 coneFlags,
                        float3 worldPosition, float3 normal, float3 geoNormal, float3 eye, float2 screenPos,
                        float3 baseColor, float roughness, float metallic, float foliageSss, MediumParameters medium,
                        inout float outPrimaryShadow)
{
    float kind = dirKind.w;
    float3 delta = posRange.xyz - worldPosition;
    float distanceSquared = dot(delta, delta);
    float distance = sqrt(distanceSquared);
    float3 toLight = kind == 1.0 ? -dirKind.xyz : delta / max(distance, 0.0001);
    bool physical = coneFlags.z > 0.5;
    float attenuation = kind == 1.0 ? 1.0 : physical ? SurfacePunctualAttenuation(distanceSquared, posRange.w)
        : pow(saturate(1.0 - distance / max(posRange.w, 0.0001)), 2.0);
    if (kind == 2.0) {
        float cone = dot(-toLight, dirKind.xyz);
        attenuation *= saturate((cone - coneFlags.y) / max(coneFlags.x - coneFlags.y, 0.0001));
    }
    // Thin two-sided foliage offset must bias toward the light side so backlit leaves do not self-shadow.
    float3 shadowNormal = (foliageSss > 0.001 && dot(geoNormal, toLight) < 0.0) ? -geoNormal : geoNormal;
    bool isPrimaryShadow = gSceneLighting.shadowControl.x == float(lightIndex + 1);
    float shadow = isPrimaryShadow
        ? SampleDirectionalShadow(worldPosition, shadowNormal, toLight, screenPos, gSceneSurface.surface.x)
        : 1.0;
    if (isPrimaryShadow)
        outPrimaryShadow = shadow;
    float3 transmission = kind == 1.0 ? MediumSurfaceTransmittance(medium, worldPosition, toLight) : float3(1.0, 1.0, 1.0);
    float lightScale = physical ? coneFlags.w : SURFACE_PI;
    float3 incoming = colorIntensity.rgb * (colorIntensity.w * lightScale);
    float NoL = saturate(dot(normal, toLight));
    float3 direct = SurfaceDirectBrdf(normal, eye, toLight, baseColor, roughness, metallic) * NoL;
    if (foliageSss > 0.001) {
        // Soft sunlit wrap adds tonal modeling across curved leaves without flattening deep shadows.
        float wrapNoL = saturate((dot(normal, toLight) + 0.18) / 1.18);
        direct += (baseColor / SURFACE_PI) * max(wrapNoL - NoL, 0.0) * (0.34 * foliageSss);
        // Use macro geometric normal for broad leaf transmission so tangent-space vein/needle normals stay crisp.
        float3 backLight = normalize(toLight + geoNormal * 0.28);
        float forwardPeak = pow(saturate(dot(eye, -backLight)), 3.2) * 1.10;
        float broadTrans = saturate(dot(-geoNormal, toLight)) * 0.44;
        float3 leafTint = baseColor * float3(1.28, 1.48, 0.36);
        direct += (leafTint / SURFACE_PI) * (forwardPeak + broadTrans) * foliageSss;
    }
    return direct * incoming * attenuation * shadow * transmission;
}

float4 FSMain(PbrVarying input) : SV_Target
{
    float4 albedoSample = gPbrMaterial.mapFlags.x > 0.5 ? gBaseColorMap.Sample(gPbrSampler, input.uv) : float4(1.0, 1.0, 1.0, 1.0);
    float alpha = saturate(albedoSample.a * gPbrMaterial.baseColorFactor.a);
    float alphaCutoff = gPbrMaterial.uvAndDetail.z;
    if (alphaCutoff > 0.001 && alpha < alphaCutoff)
        discard;

    float4 ormSample    = gPbrMaterial.mapFlags.z > 0.5 ? gOrmMap.Sample(gPbrSampler, input.uv) : float4(1.0, 1.0, 1.0, 1.0);
    float3 emissiveSample = gPbrMaterial.mapFlags.w > 0.5 ? gEmissiveMap.Sample(gPbrSampler, input.uv).rgb : float3(1.0, 1.0, 1.0);

    float3 baseColor = saturate(albedoSample.rgb * gPbrMaterial.baseColorFactor.rgb);
    float foliageSss = alphaCutoff > 0.001 ? 0.85 : 0.0;
    float ao = lerp(1.0, saturate(ormSample.r), saturate(gPbrMaterial.surfaceFactors.z));
    float roughness = clamp(ormSample.g * gPbrMaterial.surfaceFactors.x, SURFACE_MIN_ROUGHNESS, 1.0);
    float metallic = saturate(ormSample.b * gPbrMaterial.surfaceFactors.y);

    // World-space macro variation breaks up large-scale tiling and introduces organic foliage hue/translucency variety.
    float macroStrength = saturate(gPbrMaterial.uvAndDetail.w);
    if (macroStrength > 0.001) {
        float2 macroCoord = input.worldPosition.xz * 0.045 + input.worldPosition.y * 0.025;
        float n0 = PbrValueNoise(macroCoord);
        float n1 = PbrValueNoise(macroCoord * 3.1 + 17.3);
        float macro = (n0 * 0.65 + n1 * 0.35) * 2.0 - 1.0;
        if (foliageSss > 0.001) {
            float leafHue = PbrValueNoise(input.worldPosition.xz * 0.24 + input.worldPosition.y * 0.18 + 5.7) * 2.0 - 1.0;
            float3 hueShift = float3(1.0 + leafHue * 0.14 * macroStrength,
                                     1.0 + macro * 0.10 * macroStrength,
                                     1.0 - leafHue * 0.16 * macroStrength);
            baseColor = saturate(baseColor * hueShift * (1.0 + macro * 0.12 * macroStrength));
            foliageSss *= clamp(1.0 + leafHue * 0.28 * macroStrength, 0.62, 1.32);
        } else {
            baseColor = saturate(baseColor * (1.0 + macro * 0.16 * macroStrength));
            roughness = clamp(roughness + macro * 0.14 * macroStrength, SURFACE_MIN_ROUGHNESS, 1.0);
        }
    }

    float3 toEye = gOpaquePass.cameraPosition.xyz - input.worldPosition;
    float eyeDist = max(length(toEye), 0.0001);
    float3 eye = toEye / eyeDist;
    float3 geoNormal = normalize(input.worldNormal);
    // Flip geometric normal toward the viewer for two-sided foliage before applying tangent-space normal maps.
    bool backFacing = dot(geoNormal, eye) < 0.0;
    if (backFacing)
        geoNormal = -geoNormal;
    float3 N = geoNormal;
    float3 detailT = normalize(abs(geoNormal.y) < 0.99 ? cross(float3(0.0, 1.0, 0.0), geoNormal) : cross(float3(1.0, 0.0, 0.0), geoNormal));
    float3 detailB = cross(geoNormal, detailT);
    if (gPbrMaterial.mapFlags.y > 0.5) {
        float3 T = input.worldTangent.xyz - N * dot(N, input.worldTangent.xyz);
        float tLen = length(T);
        T = tLen > 1e-5 ? (T / tLen) : detailT;
        float3 B = cross(N, T) * (backFacing ? -input.worldTangent.w : input.worldTangent.w);
        detailT = T;
        detailB = B;
        float2 nmXY = (gNormalMap.Sample(gPbrSampler, input.uv).xy * 2.0 - 1.0) * gPbrMaterial.surfaceFactors.w;
        float nmZ = sqrt(saturate(1.0 - dot(nmXY, nmXY)));
        N = normalize(T * nmXY.x + B * nmXY.y + N * nmZ);
    }
    // Close-range procedural micro-detail normal and roughness breakup enhances non-metallic surfaces up close.
    float closeFade = (1.0 - smoothstep(2.2, 11.5, eyeDist)) * (1.0 - metallic);
    if (closeFade > 0.005 && foliageSss < 0.001) {
        float2 dp = input.worldPosition.xz * 22.0 + float2(input.worldPosition.y * 17.0, -input.worldPosition.y * 13.0);
        float d0 = PbrValueNoise(dp);
        float dX = PbrValueNoise(dp + float2(0.18, 0.0));
        float dY = PbrValueNoise(dp + float2(0.0, 0.18));
        float2 dGrad = float2(dX - d0, dY - d0) * (1.15 * closeFade * saturate(gPbrMaterial.surfaceFactors.w));
        N = normalize(N - detailT * dGrad.x - detailB * dGrad.y);
        roughness = clamp(roughness + (d0 - 0.5) * 0.09 * closeFade, SURFACE_MIN_ROUGHNESS, 1.0);
    }
    // Wet-porosity albedo darkening for glossy non-metallic surfaces (wet stone, damp soil).
    float wetness = (1.0 - smoothstep(0.16, 0.44, roughness)) * (1.0 - metallic) * (foliageSss < 0.001 ? 1.0 : 0.0);
    baseColor *= lerp(1.0, 0.78, wetness);
    // Keep steep grazing normal-map bumps in the viewer hemisphere instead of flipping them 180 degrees.
    float rawNoV = dot(N, eye);
    if (rawNoV < 0.02)
        N = normalize(N + eye * (0.02 - rawNoV));
    // Geometric specular anti-aliasing widens roughness where subpixel normal curvature varies rapidly.
    // Keep close-range foliage normal relief crisp while preserving full far-field anti-shimmer damping.
    float3 dndu = ddx(N);
    float3 dndv = ddy(N);
    float normalVar = saturate(0.25 * (dot(dndu, dndu) + dot(dndv, dndv)));
    float maxSpecAa = foliageSss > 0.001 ? lerp(0.055, 0.22, smoothstep(2.5, 14.0, eyeDist)) : 0.22;
    roughness = sqrt(saturate(roughness * roughness + min(2.0 * normalVar, maxSpecAa)));

    MediumParameters medium = DecodeMediumParameters(gSceneEnvironment.medium);
    float3 f0 = lerp(float3(0.04), baseColor, metallic);
    float NoV = saturate(dot(N, eye));
    bool dynamicEnvironment = gSceneEnvironment.environment.y > 0.5;
    float environmentIntensity = dynamicEnvironment ? 1.0 : gSceneEnvironment.environment.x;
    float3 diffuseEnv = gDiffuseIrradiance.SampleLevel(gEnvironmentSampler, PbrEnvironmentUv(N), 0).rgb * environmentIntensity;
    if (foliageSss > 0.001) {
        // Transmit subtle chlorophyll-tinted skylight from opposite leaf face while preserving canopy-top contrast.
        float crownHemi = lerp(0.66, 1.14, saturate(N.y * 0.5 + 0.5));
        float3 backEnv = gDiffuseIrradiance.SampleLevel(gEnvironmentSampler, PbrEnvironmentUv(-N), 0).rgb * environmentIntensity;
        diffuseEnv = (diffuseEnv * 0.74 + backEnv * float3(0.24, 0.30, 0.14)) * crownHemi;
    }
    float4 giSample = SampleSceneGiWithOcclusion(input.worldPosition, N);
    float vctSkyVis = 1.0 - saturate(giSample.a) * 0.52;
    float incidentDiffuseTransmission = dynamicEnvironment ? 1.0 : SURFACE_DIFFUSE_AVERAGE_TRANSMISSION;
    float3 radiance = diffuseEnv * vctSkyVis * baseColor * (1.0 - metallic) * SurfaceDiffuseTransmission(NoV) * incidentDiffuseTransmission * ao;
    float3 indirect = giSample.rgb * baseColor * (1.0 - metallic) * SurfaceDiffuseTransmission(NoV)
        * SURFACE_DIFFUSE_AVERAGE_TRANSMISSION * ao;
    if (gSceneGi.controls.w > 0.5)
        return float4(indirect, alpha);
    radiance += indirect;

    float primaryShadow = 1.0;
    if (gSceneLighting.lightCount.y > 0.5) {
        uint dirCount = (uint)gSceneLighting.clusterGrid.w;
        for (uint i = 0; i < dirCount; ++i) {
            uint baseIdx = i * 4;
            radiance += EvaluatePbrLight(i, gSceneLights[baseIdx], gSceneLights[baseIdx + 1], gSceneLights[baseIdx + 2], gSceneLights[baseIdx + 3],
                                         input.worldPosition, N, geoNormal, eye, input.position.xy, baseColor, roughness, metallic, foliageSss, medium,
                                         primaryShadow);
        }
        float4 clipPos = mul(gOpaquePass.viewProjection, float4(input.worldPosition, 1.0));
        float3 viewPos = mul(gSceneLighting.clusterView, float4(input.worldPosition, 1.0)).xyz;
        float depth = max(abs(viewPos.z), gSceneLighting.clusterProjection.x);
        float2 uv = saturate((clipPos.xy / max(abs(clipPos.w), 0.0001)) * 0.5 + 0.5);
        uint gx = max((uint)gSceneLighting.clusterGrid.x, 1u);
        uint gy = max((uint)gSceneLighting.clusterGrid.y, 1u);
        uint gz = max((uint)gSceneLighting.clusterGrid.z, 1u);
        uint cx = min((uint)(uv.x * float(gx)), gx - 1);
        uint cy = min((uint)(uv.y * float(gy)), gy - 1);
        float zf = floor(log(depth) * gSceneLighting.clusterProjection.z + gSceneLighting.clusterProjection.w);
        uint cz = (uint)clamp(zf, 0.0, float(gz - 1));
        uint clusterIdx = (cz * gy + cy) * gx + cx;
        float4 clusterMeta = gLightClusters[clusterIdx];
        uint listOffset = (uint)clusterMeta.x;
        uint listCount = (uint)clusterMeta.y;
        for (uint k = 0; k < listCount; ++k) {
            float4 quad = gLightClusters[listOffset + (k >> 2)];
            uint lane = k & 3u;
            uint li = (uint)(lane == 0 ? quad.x : (lane == 1 ? quad.y : (lane == 2 ? quad.z : quad.w)));
            uint baseIdx = li * 4;
            radiance += EvaluatePbrLight(li, gSceneLights[baseIdx], gSceneLights[baseIdx + 1], gSceneLights[baseIdx + 2], gSceneLights[baseIdx + 3],
                                         input.worldPosition, N, geoNormal, eye, input.position.xy, baseColor, roughness, metallic, foliageSss, medium,
                                         primaryShadow);
        }
    } else {
        for (uint i = 0; i < (uint)gSceneLighting.lightCount.x; ++i) {
            radiance += EvaluatePbrLight(i, gSceneLighting.positions[i], gSceneLighting.directions[i], gSceneLighting.colors[i],
                                         gSceneLighting.cones[i], input.worldPosition, N, geoNormal, eye, input.position.xy, baseColor, roughness,
                                         metallic, foliageSss, medium, primaryShadow);
        }
    }

    radiance += emissiveSample * gPbrMaterial.emissiveFactor.rgb * max(gPbrMaterial.emissiveFactor.w, 0.0);

    uint width, height, levels;
    gSpecularEnvironment.GetDimensions(0, width, height, levels);
    float3 prefiltered = gSpecularEnvironment.SampleLevel(gEnvironmentSampler, PbrEnvironmentUv(reflect(-eye, N)), roughness * (levels - 1)).rgb;
    float2 brdf = gBrdfIntegration.SampleLevel(gBrdfSampler, float2(NoV, roughness), 0).rg;
    // Lagarde Frostbite specular occlusion + shadow-canopy specular damping prevents chalky sky glare inside deep shade,
    // while preserving subtle upward sky-sheen on shaded waxy leaves so normal-mapped veins remain readable.
    float specOccl = saturate(pow(NoV + ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
    float shadedSpecFloor = foliageSss > 0.001 ? lerp(0.36, 0.64, saturate(N.y * 0.5 + 0.5)) : lerp(0.32, 0.76, 1.0 - roughness);
    float shadowSpecDamp = lerp(shadedSpecFloor, 1.0, primaryShadow);
    float3 specular = prefiltered * (f0 * brdf.x + brdf.y) * environmentIntensity * specOccl * shadowSpecDamp * lerp(0.60, 1.0, vctSkyVis);
    return float4(radiance + specular, alpha);
}
