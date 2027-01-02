#ifndef AURORA_LIT_SHADING
#define AURORA_LIT_SHADING

float2 EnvironmentUv(float3 direction)
{
    return float2(atan2(direction.z, direction.x) / (2 * 3.14159265) + .5, acos(clamp(direction.y, -1, 1)) / 3.14159265);
}

float3 EvaluateSceneLight(uint lightIndex,
                          float4 posRange,
                          float4 dirKind,
                          float4 colorIntensity,
                          float4 coneFlags,
                          float3 worldPosition,
                          float3 normal,
                          float3 eye,
                          float2 screenPos,
                          float3 cameraPosition,
                          float3 baseColor,
                          float roughness,
                          float metallic,
                          MediumParameters medium)
{
    float kind = dirKind.w;
    float3 delta = posRange.xyz - worldPosition;
    float distanceSquared = dot(delta, delta);
    float distance = sqrt(distanceSquared);
    float3 toLight = kind == 1 ? -dirKind.xyz : delta / max(distance, 0.0001);
    bool physical = coneFlags.z > 0.5;
    float attenuation = kind == 1 ? 1.0 : physical ? SurfacePunctualAttenuation(distanceSquared, posRange.w)
        : pow(saturate(1.0 - distance / max(posRange.w, 0.0001)), 2);
    if (kind == 2) {
        float cone = dot(-toLight, dirKind.xyz);
        attenuation *= saturate((cone - coneFlags.y) / max(coneFlags.x - coneFlags.y, 0.0001));
    }
    float shadow = gSceneLighting.shadowControl.x == float(lightIndex + 1)
        ? SampleDirectionalShadow(worldPosition, normal, toLight, screenPos, DrawReceivesShadow() ? 1.0 : 0.0, cameraPosition)
        : 1.0;
    float3 transmission = kind == 1 ? MediumSurfaceTransmittance(medium, worldPosition, toLight) : float3(1, 1, 1);
    float lightScale = physical ? coneFlags.w : SURFACE_PI;
    float3 incoming = colorIntensity.rgb * (colorIntensity.w * lightScale);
    return SurfaceDirectBrdf(normal, eye, toLight, baseColor, roughness, metallic) * incoming
        * saturate(dot(normal, toLight)) * attenuation * shadow * transmission;
}

float4 ShadeLitSurfacePass(float3 worldPosition,
                           float3 normal,
                           float2 screenPos,
                           float3 cameraPosition,
                           float4x4 viewProjection,
                           float4 tint,
                           float roughness,
                           float metallic,
                           float emissiveStrength)
{
    MediumParameters medium = DecodeMediumParameters(gSceneEnvironment.medium);
    float3 toEye = cameraPosition - worldPosition;
    float3 eye = toEye / max(length(toEye), .0001);
    float3 baseColor = saturate(tint.rgb);
    roughness = clamp(roughness, SURFACE_MIN_ROUGHNESS, 1.0);
    metallic = saturate(metallic);
    float3 f0 = lerp(float3(0.04), baseColor, metallic);
    float NoV = saturate(dot(normal, eye));
    bool dynamicEnvironment = gSceneEnvironment.environment.y > 0.5;
    float environmentIntensity = dynamicEnvironment ? 1.0 : gSceneEnvironment.environment.x;
    float3 diffuse = gDiffuseIrradiance.SampleLevel(gEnvironmentSampler, EnvironmentUv(normal), 0).rgb * environmentIntensity;
    float incidentDiffuseTransmission = dynamicEnvironment ? 1.0 : SURFACE_DIFFUSE_AVERAGE_TRANSMISSION;
    float3 radiance = diffuse * baseColor * (1.0 - metallic) * SurfaceDiffuseTransmission(NoV) * incidentDiffuseTransmission;
    float preExp = gGlobal.exposureParams.x > 0.0 ? gGlobal.exposureParams.x : 1.0;
#if !AURORA_MOBILE_PROFILE
    float3 indirect = SampleSceneGi(worldPosition, normal) * baseColor * (1.0 - metallic) * SurfaceDiffuseTransmission(NoV)
        * SURFACE_DIFFUSE_AVERAGE_TRANSMISSION;
    if (gSceneGi.controls.w > 0.5)
        return float4(min(max(indirect * preExp, 0.0), 65000.0), tint.a);
    radiance += indirect;
#endif
    if (gSceneLighting.lightCount.y > 0.5) {
        uint dirCount = (uint)gSceneLighting.clusterGrid.w;
        for (uint i = 0; i < dirCount; ++i) {
            uint baseIdx = i * 4;
            radiance += EvaluateSceneLight(i, gSceneLights[baseIdx], gSceneLights[baseIdx + 1], gSceneLights[baseIdx + 2], gSceneLights[baseIdx + 3],
                                           worldPosition, normal, eye, screenPos, cameraPosition, baseColor, roughness, metallic, medium);
        }
        float4 clipPos = mul(viewProjection, float4(worldPosition, 1));
        float3 viewPos = mul(gSceneLighting.clusterView, float4(worldPosition, 1)).xyz;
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
            radiance += EvaluateSceneLight(li, gSceneLights[baseIdx], gSceneLights[baseIdx + 1], gSceneLights[baseIdx + 2], gSceneLights[baseIdx + 3],
                                           worldPosition, normal, eye, screenPos, cameraPosition, baseColor, roughness, metallic, medium);
        }
    } else {
        for (uint i = 0; i < (uint)gSceneLighting.lightCount.x; ++i) {
            radiance += EvaluateSceneLight(i, gSceneLighting.positions[i], gSceneLighting.directions[i], gSceneLighting.colors[i],
                                           gSceneLighting.cones[i], worldPosition, normal, eye, screenPos, cameraPosition, baseColor, roughness, metallic, medium);
        }
    }
    radiance += baseColor * max(emissiveStrength, 0.0);
    uint width, height, levels;
    gSpecularEnvironment.GetDimensions(0, width, height, levels);
    float3 prefiltered = gSpecularEnvironment.SampleLevel(gEnvironmentSampler, EnvironmentUv(reflect(-eye, normal)), roughness * (levels - 1)).rgb;
    float2 brdf = gBrdfIntegration.SampleLevel(gBrdfSampler, float2(NoV, roughness), 0).rg;
    float3 specular = prefiltered * (f0 * brdf.x + brdf.y) * environmentIntensity;
    return float4(min(max((radiance + specular) * preExp, 0.0), 65000.0), tint.a);
}

#endif
