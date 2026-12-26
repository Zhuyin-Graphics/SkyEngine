#include <aurora/pipeline/GlobalBlock.slangh>
#include <aurora/pipeline/TransparentPass.slangh>
#include <aurora/pipeline/SceneBatch.slangh>
#include <aurora/pipeline/WaterMaterialBlock.slangh>
#include <aurora/pipeline/SceneLightingPass.slangh>
#include <aurora/pipeline/SceneSurfaceBatch.slangh>
#include <aurora/pipeline/SceneEnvironmentPass.slangh>
#define AURORA_MEDIUM_TRANSMITTANCE_TEXTURE gMediumTransmittance
#define AURORA_MEDIUM_CLOUD_OPTICAL_TEXTURE gCloudOpticalDepth
#include <aurora/MediumTransport.slang>
#include <aurora/materials/SurfaceLighting.slang>
#define AURORA_SHADOW_CAMERA_POSITION gTransparentPass.cameraPosition.xyz
#include <aurora/materials/ShadowSampling.slang>
#include <aurora/pipeline/SceneGiCommon.slang>

struct WaterVarying
{
    float4 position      : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal   : TEXCOORD1;
};

WaterVarying VSMain(float3 position : POSITION, float3 normal : NORMAL)
{
    WaterVarying result;
    float4 world = mul(gSceneBatch.world, float4(position, 1.0));
    result.position = mul(gTransparentPass.viewProjection, world);
    result.worldPosition = world.xyz;
    float3 wNormal = mul((float3x3)gSceneBatch.world, normal);
    float nLen = length(wNormal);
    result.worldNormal = nLen > 1e-5 ? (wNormal / nLen) : float3(0.0, 1.0, 0.0);
    return result;
}

float WaterHash21(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float WaterValueNoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = WaterHash21(i);
    float b = WaterHash21(i + float2(1.0, 0.0));
    float c = WaterHash21(i + float2(0.0, 1.0));
    float d = WaterHash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

float WaterWaveHeight(float2 p, float t)
{
    // Flow-advected multi-scale surface ripples with fBm breakup.
    float2 flowA = p + float2(-t * 0.62, -t * 0.16);
    float2 flowB = p * 1.85 + float2(-t * 0.94, t * 0.28);
    float nA = WaterValueNoise(flowA * 1.15);
    float nB = WaterValueNoise(flowB * 1.55);
    float w0 = sin(flowA.x * 1.35 + flowA.y * 0.85 + nA * 2.2) * 0.36;
    float w1 = sin(flowB.x * -0.95 + flowB.y * 1.65 - nB * 1.9) * 0.24;
    float w2 = (nA - 0.5) * 0.42 + (nB - 0.5) * 0.26;
    float w3 = cos(p.x * 4.4 - t * 2.8 + p.y * 2.9) * 0.08;
    return w0 + w1 + w2 + w3;
}

float3 EvaluateWaterNormal(float2 xz, float scale, float speed, float strength, float t)
{
    float2 p = xz * max(scale, 0.01);
    float eps = 0.06;
    float ts = t * speed;
    float hC = WaterWaveHeight(p, ts);
    float hX = WaterWaveHeight(p + float2(eps, 0.0), ts);
    float hZ = WaterWaveHeight(p + float2(0.0, eps), ts);
    float2 grad = float2(hX - hC, hZ - hC) / eps;
    return normalize(float3(-grad.x * strength, 1.0, -grad.y * strength));
}

float EvaluateCaustics(float2 bedXZ, float t)
{
    float2 p1 = bedXZ * 2.15 + float2(-t * 0.58, -t * 0.14);
    float2 p2 = bedXZ * 3.05 + float2(-t * 0.82, t * 0.26);
    float c1 = abs(WaterValueNoise(p1) * 2.0 - 1.0);
    float c2 = abs(WaterValueNoise(p2 + float2(c1 * 0.65, -c1 * 0.45)) * 2.0 - 1.0);
    float ridge = pow(saturate(1.0 - min(c1, c2) * 1.35), 3.2);
    return ridge;
}

float2 WaterEnvUv(float3 d)
{
    return float2(atan2(d.z, d.x) / (2.0 * 3.14159265) + 0.5, acos(clamp(d.y, -1.0, 1.0)) / 3.14159265);
}

float3 WaterReconstructWorld(float2 uv, float rawDepth)
{
    float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float4 worldH = mul(gTransparentPass.invViewProjection, float4(ndc, rawDepth, 1.0));
    return worldH.xyz / max(abs(worldH.w), 1e-5);
}

float4 FSMain(WaterVarying input) : SV_Target
{
    float t = gGlobal.frameTime.x;
    float3 toEye = gTransparentPass.cameraPosition.xyz - input.worldPosition;
    float dist = max(length(toEye), 0.0001);
    float3 eye = toEye / dist;
    bool reverseZ = gTransparentPass.cameraPosition.w > 0.5;
    float2 screenSize = max(gTransparentPass.screenParams.xy, float2(1.0, 1.0));
    float2 invScreen = gTransparentPass.screenParams.zw;
    float2 screenUv = clamp(input.position.xy * invScreen, invScreen * 0.5, 1.0 - invScreen * 0.5);
    int2 screenPx = clamp(int2(input.position.xy), int2(0, 0), int2(screenSize) - 1);

    // Distance-damp high-frequency wave normal so distant water avoids specular shimmering.
    float waveDistFade = lerp(1.0, 0.35, smoothstep(8.0, 42.0, dist));
    float3 N = EvaluateWaterNormal(input.worldPosition.xz, gWaterMaterial.waveParams.x, gWaterMaterial.waveParams.y,
                                   gWaterMaterial.waveParams.z * waveDistFade, t);
    float NoV = saturate(dot(N, eye));
    float fresnel = saturate(gWaterMaterial.surfaceParams.y + (1.0 - gWaterMaterial.surfaceParams.y) * pow(1.0 - NoV, 5.0));
    float roughness = clamp(gWaterMaterial.surfaceParams.x, SURFACE_MIN_ROUGHNESS, 1.0);
    bool isFlowingStream = gWaterMaterial.waveParams.z >= 0.04;

    // Exact linear water column depth from opaque scene depth behind this water pixel.
    float rawBedDepth = gSceneDepth.Load(int3(screenPx, 0));
    bool bedIsSky = reverseZ ? (rawBedDepth <= 1e-6) : (rawBedDepth >= 1.0 - 1e-6);
    float3 bedWorld = bedIsSky ? (input.worldPosition - float3(0.0, 2.5, 0.0)) : WaterReconstructWorld(screenUv, rawBedDepth);
    float rayWaterDist = bedIsSky ? 2.5 : max(length(bedWorld - input.worldPosition), 0.0);
    float waterDepth = bedIsSky ? 1.5 : max(input.worldPosition.y - bedWorld.y, 0.0);

    // Depth-protected screen-space refraction rejects foreground occluders above the water plane.
    float refractStrength = (isFlowingStream ? 0.042 : 0.008) * saturate(rayWaterDist * 2.0) / max(dist * 0.25 + 0.65, 0.65);
    float2 refractUv = clamp(screenUv + N.xz * refractStrength, invScreen * 1.5, 1.0 - invScreen * 1.5);
    int2 refractPx = clamp(int2(refractUv * screenSize), int2(0, 0), int2(screenSize) - 1);
    float refractRawDepth = gSceneDepth.Load(int3(refractPx, 0));
    bool refractIsSky = reverseZ ? (refractRawDepth <= 1e-6) : (refractRawDepth >= 1.0 - 1e-6);
    float3 refractBedWorld = refractIsSky ? bedWorld : WaterReconstructWorld(refractUv, refractRawDepth);
    bool validRefract = !refractIsSky && (refractBedWorld.y <= input.worldPosition.y + 0.03);
    float2 finalRefractUv = validRefract ? refractUv : screenUv;
    float3 finalBedWorld = validRefract ? refractBedWorld : bedWorld;
    float finalRayDist = validRefract ? max(length(finalBedWorld - input.worldPosition), 0.0) : rayWaterDist;
    float finalColDepth = validRefract ? max(input.worldPosition.y - finalBedWorld.y, 0.0) : waterDepth;

    float3 sceneBedColor = gSceneColor.SampleLevel(gSceneColorSampler, finalRefractUv, 0).rgb;

    // Evaluate sunlight, shadow, and atmospheric transmission at water surface.
    MediumParameters medium = DecodeMediumParameters(gSceneEnvironment.medium);
    uint envW, envH, envLevels;
    gSpecularEnvironment.GetDimensions(0, envW, envH, envLevels);
    bool dynamicEnvironment = gSceneEnvironment.environment.y > 0.5;
    float envIntensity = dynamicEnvironment ? 1.0 : gSceneEnvironment.environment.x;

    float3 directSpec = float3(0.0, 0.0, 0.0);
    float3 directSunIrradiance = float3(0.0, 0.0, 0.0);
    float sunShadow = 1.0;
    float3 geoNormal = normalize(input.worldNormal);
    float3 diffuseEnv = gDiffuseIrradiance.SampleLevel(gEnvironmentSampler, WaterEnvUv(geoNormal), 0).rgb * envIntensity;
    uint dirCount = gSceneLighting.lightCount.y > 0.5 ? (uint)gSceneLighting.clusterGrid.w : (uint)gSceneLighting.lightCount.x;
    for (uint i = 0; i < min(dirCount, 4u); ++i) {
        float4 dirKind = gSceneLighting.lightCount.y > 0.5 ? gSceneLights[i * 4 + 1] : gSceneLighting.directions[i];
        if (dirKind.w != 1.0)
            continue;
        float4 colInt = gSceneLighting.lightCount.y > 0.5 ? gSceneLights[i * 4 + 2] : gSceneLighting.colors[i];
        float4 coneFl = gSceneLighting.lightCount.y > 0.5 ? gSceneLights[i * 4 + 3] : gSceneLighting.cones[i];
        float3 toLight = -dirKind.xyz;
        float lightScale = coneFl.z > 0.5 ? coneFl.w : SURFACE_PI;
        float shadow = gSceneLighting.shadowControl.x == float(i + 1u)
            ? SampleDirectionalShadow(input.worldPosition, geoNormal, toLight, input.position.xy, gSceneSurface.surface.x)
            : 1.0;
        if (gSceneLighting.shadowControl.x == float(i + 1u))
            sunShadow = shadow;
        float3 transmission = MediumSurfaceTransmittance(medium, input.worldPosition, toLight);
        float3 incoming = colInt.rgb * (colInt.w * lightScale) * transmission;
        directSunIrradiance += incoming * saturate(dot(geoNormal, toLight)) * shadow;
        directSpec += SurfaceDirectBrdf(N, eye, toLight, float3(0.0, 0.0, 0.0), roughness, 0.0)
            * incoming * saturate(dot(N, toLight)) * max(gWaterMaterial.surfaceParams.z, 1.0) * shadow;
    }

    // Beer-Lambert absorption, underwater scatter, and sunlit bed caustics.
    float3 waterIrradiance = (dynamicEnvironment || envIntensity > 0.0)
        ? (diffuseEnv * 0.72 + directSunIrradiance * (1.0 / SURFACE_PI))
        : lerp(float3(0.35, 0.35, 0.35), float3(1.0, 1.0, 1.0), sunShadow);
    float3 absorbRate = max(float3(1.0, 1.0, 1.0) - gWaterMaterial.shallowColor.rgb, float3(0.18, 0.12, 0.08))
        * max(gWaterMaterial.deepColor.w, 0.35) * 1.45;
    float3 transmittance = exp(-finalRayDist * absorbRate);
    float causticMask = isFlowingStream
        ? (EvaluateCaustics(finalBedWorld.xz, t) * sunShadow * smoothstep(0.02, 0.22, finalColDepth) * exp(-finalColDepth * 1.4))
        : 0.0;
    float3 bedWithCaustics = sceneBedColor + directSunIrradiance * (causticMask * 0.14);
    float3 deepScatter = gWaterMaterial.deepColor.rgb * waterIrradiance * 0.55;
    float3 refracted = bedWithCaustics * transmittance + deepScatter * (1.0 - transmittance);

    // Screen-space reflections for nearby geometry; water runs post-TSAA so use deterministic binary refinement without dither.
    float3 reflDir = reflect(-eye, N);
    if (reflDir.y < 0.015)
        reflDir = normalize(float3(reflDir.x, 0.015, reflDir.z));
    float4 giSample = SampleSceneGiWithOcclusion(input.worldPosition + float3(0.0, 0.12, 0.0), geoNormal);
    float vctSkyVis = 1.0 - saturate(giSample.a) * 0.72;
    float envScale = isFlowingStream
        ? (lerp(0.24, 0.92, vctSkyVis) * lerp(0.50, 1.0, sunShadow))
        : (lerp(0.14, 0.56, vctSkyVis) * lerp(0.26, 0.78, sunShadow));
    float3 envRefl = gSpecularEnvironment.SampleLevel(gEnvironmentSampler, WaterEnvUv(reflDir), roughness * (envLevels - 1)).rgb
        * envIntensity * envScale;
    // Blend local VCT bounce into the reflection fallback so occluded water reflects nearby canopy/geometry instead of open sky.
    envRefl += giSample.rgb * (isFlowingStream ? 0.38 : 0.24);

    float3 ssrColor = envRefl;
    float ssrWeight = 0.0;
    float3 rayOrigin = input.worldPosition + geoNormal * 0.04;
    float maxReflDist = isFlowingStream ? 18.0 : 32.0;
    float prevT = 0.05;
    for (uint s = 0u; s < 24u; ++s) {
        float u = (float(s) + 1.0) / 24.0;
        float marchT = 0.10 + maxReflDist * (u * u);
        float3 sampleWorld = rayOrigin + reflDir * marchT;
        float4 clip = mul(gTransparentPass.uvViewProjection, float4(sampleWorld, 1.0));
        if (clip.w <= 1e-4)
            break;
        float3 ndc = clip.xyz / clip.w;
        float2 uv = ndc.xy * float2(0.5, -0.5) + 0.5;
        if (any(uv <= 0.004) || any(uv >= 0.996) || ndc.z <= 0.0 || ndc.z >= 1.0)
            break;
        int2 px = clamp(int2(uv * screenSize), int2(0, 0), int2(screenSize) - 1);
        float sceneZ = gSceneDepth.Load(int3(px, 0));
        bool isSkyHit = reverseZ ? (sceneZ <= 1e-6) : (sceneZ >= 1.0 - 1e-6);
        if (isSkyHit) {
            prevT = marchT;
            continue;
        }
        bool behind = reverseZ ? (ndc.z < sceneZ) : (ndc.z > sceneZ);
        if (!behind) {
            prevT = marchT;
            continue;
        }
        // 4-step binary refinement removes stepping bands cleanly without stochastic grain.
        float loT = prevT;
        float hiT = marchT;
        float2 hitUv = uv;
        float hitZ = sceneZ;
        for (uint b = 0u; b < 4u; ++b) {
            float midT = 0.5 * (loT + hiT);
            float3 midWorld = rayOrigin + reflDir * midT;
            float4 midClip = mul(gTransparentPass.uvViewProjection, float4(midWorld, 1.0));
            if (midClip.w <= 1e-4)
                break;
            float3 midNdc = midClip.xyz / midClip.w;
            float2 midUv = midNdc.xy * float2(0.5, -0.5) + 0.5;
            if (any(midUv <= 0.002) || any(midUv >= 0.998))
                break;
            int2 midPx = clamp(int2(midUv * screenSize), int2(0, 0), int2(screenSize) - 1);
            float midSceneZ = gSceneDepth.Load(int3(midPx, 0));
            bool midSky = reverseZ ? (midSceneZ <= 1e-6) : (midSceneZ >= 1.0 - 1e-6);
            bool midBehind = !midSky && (reverseZ ? (midNdc.z < midSceneZ) : (midNdc.z > midSceneZ));
            if (midBehind) {
                hiT = midT;
                hitUv = midUv;
                hitZ = midSceneZ;
            } else {
                loT = midT;
            }
        }
        float3 refinedSample = rayOrigin + reflDir * hiT;
        float3 hitWorld = WaterReconstructWorld(hitUv, hitZ);
        float thickness = lerp(0.28, 2.0, u);
        if (hitWorld.y >= input.worldPosition.y - 0.10 && length(hitWorld - refinedSample) <= thickness) {
            float edge = min(min(hitUv.x, 1.0 - hitUv.x), min(hitUv.y, 1.0 - hitUv.y));
            float edgeFade = smoothstep(0.0, 0.12, edge);
            float distFade = 1.0 - smoothstep(0.68, 1.0, u);
            ssrColor = gSceneColor.SampleLevel(gSceneColorSampler, hitUv, 0).rgb;
            ssrWeight = edgeFade * distFade * 0.94;
            break;
        }
        prevT = marchT;
    }
    float3 reflection = lerp(envRefl, ssrColor, ssrWeight);

    // Subtle shallow-water contact foam near emergent geometry and banks.
    float foam = 0.0;
    if (isFlowingStream) {
        float foamBand = (1.0 - smoothstep(0.012, 0.095, finalColDepth)) * smoothstep(0.004, 0.030, finalColDepth);
        float fNoise = WaterValueNoise(input.worldPosition.xz * 5.6 + float2(-t * 0.95, t * 0.18));
        float fDetail = WaterValueNoise(input.worldPosition.xz * 14.0 + float2(-t * 1.45, -t * 0.35));
        float wisp = smoothstep(0.46, 0.78, fNoise * 0.62 + fDetail * 0.38);
        foam = saturate(foamBand * wisp * 1.15) * 0.22;
    }
    float3 foamColor = float3(0.76, 0.80, 0.82) * (diffuseEnv * 0.50 + directSunIrradiance * (0.38 / SURFACE_PI));

    // Low-wave puddles use subdued grazing Fresnel compared to open flowing water.
    float effectiveFresnel = isFlowingStream ? lerp(0.04, 0.92, fresnel) : lerp(0.05, 0.68, fresnel);
    float3 color = lerp(refracted, reflection, effectiveFresnel) + directSpec * (isFlowingStream ? 1.0 : 0.45);
    color = lerp(color, foamColor, foam);

    // Organic depth-feathered shoreline alpha avoids hard polygon edges.
    float shoreNoise = WaterValueNoise(input.worldPosition.xz * 3.8);
    float edgeFeather = isFlowingStream
        ? smoothstep(0.0, 0.12, finalRayDist)
        : smoothstep(0.006, 0.055, finalColDepth + (shoreNoise - 0.5) * 0.018);
    return float4(color, saturate(max(edgeFeather, foam * 0.65)));
}
