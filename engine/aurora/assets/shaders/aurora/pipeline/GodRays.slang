#include <aurora/pipeline/GodRaysPass.slangh>

static const float GODRAYS_PI = 3.14159265359;

float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

float GodRaysIgn(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float GodRaysHash3(float3 p)
{
    p = frac(p * 0.1031);
    p += dot(p, p.yzx + 33.33);
    return frac((p.x + p.y) * p.z);
}

float GodRaysNoise3(float3 p)
{
    float3 i = floor(p);
    float3 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float n000 = GodRaysHash3(i + float3(0, 0, 0));
    float n100 = GodRaysHash3(i + float3(1, 0, 0));
    float n010 = GodRaysHash3(i + float3(0, 1, 0));
    float n110 = GodRaysHash3(i + float3(1, 1, 0));
    float n001 = GodRaysHash3(i + float3(0, 0, 1));
    float n101 = GodRaysHash3(i + float3(1, 0, 1));
    float n011 = GodRaysHash3(i + float3(0, 1, 1));
    float n111 = GodRaysHash3(i + float3(1, 1, 1));
    float nx00 = lerp(n000, n100, f.x);
    float nx10 = lerp(n010, n110, f.x);
    float nx01 = lerp(n001, n101, f.x);
    float nx11 = lerp(n011, n111, f.x);
    return lerp(lerp(nx00, nx10, f.y), lerp(nx01, nx11, f.y), f.z);
}

float4x4 GodRaysCascadeMatrix(uint cascade)
{
    if (cascade == 0u)
        return gGodRays.shadowViewProjection0;
    if (cascade == 1u)
        return gGodRays.shadowViewProjection1;
    if (cascade == 2u)
        return gGodRays.shadowViewProjection2;
    return gGodRays.shadowViewProjection3;
}

float GodRaysCascadeSplit(uint cascade)
{
    if (cascade == 0u)
        return gGodRays.shadowCascadeSplits.x;
    if (cascade == 1u)
        return gGodRays.shadowCascadeSplits.y;
    if (cascade == 2u)
        return gGodRays.shadowCascadeSplits.z;
    return gGodRays.shadowCascadeSplits.w;
}

float SampleGodRaysShadowVisibility(float3 worldPos)
{
    if (gGodRays.tuning.w < 0.5)
        return 1.0;

    float3 camPos = gGodRays.cameraPosition.xyz;
    float3 camFwd = gGodRays.shadowCameraForward.xyz;
    float maxShadowDist = gGodRays.shadowCameraForward.w;
    float viewDepth = dot(worldPos - camPos, camFwd);
    if (viewDepth <= 0.0 || viewDepth >= maxShadowDist)
        return 1.0;

    uint cascadeCount = clamp((uint)(gGodRays.shadowControl.y + 0.5), 1u, 4u);
    uint cascade = cascadeCount - 1u;
    for (uint c = 0u; c + 1u < cascadeCount; ++c) {
        if (viewDepth <= GodRaysCascadeSplit(c)) {
            cascade = c;
            break;
        }
    }

    float4 projected = mul(GodRaysCascadeMatrix(cascade), float4(worldPos, 1.0));
    float3 p = projected.xyz / max(abs(projected.w), 1e-5);
    float2 uv = p.xy * float2(0.5, gGodRays.shadowControl.x * 0.5) + 0.5;
    if (any(uv <= 0.001) || any(uv >= 0.999) || p.z <= 0.0 || p.z >= 1.0)
        return 1.0;

    float shadowDepth = gGodRaysShadow.SampleLevel(gGodRaysShadowSampler, float3(uv, float(cascade)), 0.0);
    float lit = (p.z <= shadowDepth + 0.0008) ? 1.0 : 0.0;

    float fadeFrac = saturate(gGodRays.shadowControl.z);
    if (fadeFrac > 1e-4) {
        float fadeStart = maxShadowDist * (1.0 - fadeFrac);
        if (viewDepth > fadeStart)
            lit = lerp(lit, 1.0, smoothstep(fadeStart, maxShadowDist, viewDepth));
    }
    return lit;
}

float GodRaysLinearDistance(float2 fullPos, float rawDepth, out float3 rayDir)
{
    bool reverseZ = gGodRays.cameraPosition.w > 0.5;
    float2 invFull = 1.0 / max(gGodRays.viewport.zw, float2(1.0, 1.0));
    float clipYSign = gGodRays.shadowControl.x;
    float2 clip = (fullPos * invFull * 2.0 - 1.0) * float2(1.0, clipYSign);
    float3 origin = gGodRays.cameraPosition.xyz;
    float4 farPt = mul(gGodRays.inverseViewProjection, float4(clip, reverseZ ? 0.0 : 1.0, 1.0));
    rayDir = normalize(farPt.xyz - origin * farPt.w);

    bool isSky = reverseZ ? (rawDepth <= 1e-6) : (rawDepth >= 1.0 - 1e-6);
    if (isSky)
        return gGodRays.volumeParams.y;
    float4 worldPt = mul(gGodRays.inverseViewProjection, float4(clip, rawDepth, 1.0));
    float3 endWorld = worldPt.xyz / max(abs(worldPt.w), 1e-5);
    return length(endWorld - origin);
}

float GodRaysPhase(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 0.005);
    float hg = (1.0 - g2) / (4.0 * GODRAYS_PI * denom * sqrt(denom));
    float iso = 1.0 / (4.0 * GODRAYS_PI);
    // Forward Mie glow dominates volumetric shafts with subtle isotropic dust scatter.
    return lerp(iso, hg, 0.86);
}

float4 FSGodRays(float4 position : SV_Position) : SV_Target
{
    float2 fullSize = max(gGodRays.viewport.zw, float2(1.0, 1.0));
    float2 halfSize = max(gGodRays.viewport.xy, float2(1.0, 1.0));
    float2 scaleToFull = fullSize / halfSize;
    float2 fullPos = position.xy * scaleToFull;
    int2 fullPx = clamp(int2(fullPos), int2(0, 0), int2(fullSize) - 1);
    float rawDepth = gGodRaysDepth.Load(int3(fullPx, 0));

    float3 rayDir;
    float sceneDist = GodRaysLinearDistance(fullPos, rawDepth, rayDir);
    float maxDist = max(gGodRays.volumeParams.y, 1.0);
    float marchDist = min(sceneDist, maxDist);
    float nearStart = 0.6;
    if (marchDist <= nearStart || gGodRays.tuning.x <= 1e-4 || gGodRays.sunDirection.w <= 1e-4)
        return float4(0.0, 0.0, 0.0, sceneDist);

    float density = max(gGodRays.volumeParams.x, 0.0);
    float heightFalloff = max(gGodRays.volumeParams.z, 0.0);
    float baseHeight = gGodRays.volumeParams.w;
    uint steps = clamp((uint)(gGodRays.tuning.y + 0.5), 8u, 64u);
    float jitter = frac(GodRaysIgn(position.xy) + gGodRays.tuning.z);

    float3 origin = gGodRays.cameraPosition.xyz;
    float span = marchDist - nearStart;
    float transmittance = 1.0;
    float inscatter = 0.0;
    float valleyMistSun = 0.0;
    float valleyMistShade = 0.0;
    float prevT = nearStart;

    for (uint i = 0u; i < steps; ++i) {
        float u0 = (float(i) + jitter) / float(steps);
        float u1 = (float(i + 1u)) / float(steps);
        // Mild near-bias allocates extra samples where foreground occluders carve sharp shafts.
        float nextT = nearStart + span * pow(u1, 1.18);
        float sampleT = nearStart + span * pow(saturate(u0), 1.18);
        float dt = max(nextT - prevT, 0.0);
        prevT = nextT;

        float3 samplePos = origin + rayDir * sampleT;
        float h = max(samplePos.y - baseHeight, 0.0);
        float heightFactor = exp(-h * heightFalloff);
        float valleyHeight = exp(-h * (heightFalloff * 1.9));
        float depthGate = smoothstep(8.5, 26.0, sampleT);
        float dustWisp = 0.80 + 0.40 * GodRaysNoise3(samplePos * 0.14);
        float localDensity = density * heightFactor * dustWisp;

        float lit = SampleGodRaysShadowVisibility(samplePos);
        float stepExt = localDensity * dt;
        float stepTrans = exp(-stepExt);
        float scatter = (1.0 - stepTrans);
        float contrib = transmittance * scatter;
        inscatter += contrib * lit;
        float valleyContrib = contrib * valleyHeight * depthGate;
        valleyMistSun += valleyContrib * lit;
        valleyMistShade += valleyContrib * (1.0 - lit);
        transmittance *= stepTrans;
        if (transmittance < 0.02)
            break;
    }

    float3 toSun = normalize(gGodRays.sunDirection.xyz);
    float cosTheta = dot(rayDir, toSun);
    float phase = GodRaysPhase(cosTheta, clamp(gGodRays.sunColor.w, 0.05, 0.94));
    // Emphasize sunward shafts without throwing flat ambient haze onto shadowed surfaces off-axis.
    float sunAlign = 0.28 + 0.72 * saturate(cosTheta * 0.5 + 0.5);
    float3 shaftRadiance = gGodRays.sunColor.rgb * (gGodRays.sunDirection.w * gGodRays.tuning.x * phase * sunAlign * inscatter);
    // Distance-gated low-valley aerial depth mist separates foreground, midground, and background planes cleanly.
    float3 sunlitHaze = gGodRays.sunColor.rgb * float3(0.92, 0.96, 1.02) * (valleyMistSun * gGodRays.tuning.x * 0.24);
    float3 shadedHaze = float3(0.11, 0.17, 0.23) * (valleyMistShade * gGodRays.tuning.x * 0.14);
    // Soft highlight compression keeps strong backlit shafts rich instead of clipping to flat white.
    shaftRadiance = shaftRadiance / (1.0 + shaftRadiance * 0.42);
    shaftRadiance = min(shaftRadiance + sunlitHaze + shadedHaze, float3(3.2, 3.2, 3.2));
    return float4(shaftRadiance, sceneDist);
}

float4 FSComposite(float4 position : SV_Position) : SV_Target
{
    float2 fullSize = max(gGodRays.viewport.zw, float2(1.0, 1.0));
    float2 halfSize = max(gGodRays.viewport.xy, float2(1.0, 1.0));
    int2 fullPx = clamp(int2(position.xy), int2(0, 0), int2(fullSize) - 1);
    float rawDepth = gGodRaysDepth.Load(int3(fullPx, 0));

    float3 dummyDir;
    float centerDist = GodRaysLinearDistance(position.xy, rawDepth, dummyDir);
    float2 halfPos = position.xy * (halfSize / fullSize) - 0.5;
    int2 basePx = int2(floor(halfPos));
    int2 maxHalf = int2(halfSize) - 1;

    static const float kGauss[5] = {0.0625, 0.25, 0.375, 0.25, 0.0625};
    float3 accum = float3(0.0, 0.0, 0.0);
    float wSum = 0.0;
    float depthSigma = max(centerDist * 0.14, 1.25);

    for (int y = -2; y <= 2; ++y) {
        float wy = kGauss[y + 2];
        for (int x = -2; x <= 2; ++x) {
            int2 sp = clamp(basePx + int2(x, y), int2(0, 0), maxHalf);
            float4 s = gGodRaysShafts.Load(int3(sp, 0));
            float depthW = exp(-abs(s.w - centerDist) / depthSigma);
            float w = wy * kGauss[x + 2] * depthW;
            accum += s.rgb * w;
            wSum += w;
        }
    }

    float3 shafts = wSum > 1e-5 ? (accum / wSum) : gGodRaysShafts.Load(int3(clamp(basePx, int2(0, 0), maxHalf), 0)).rgb;
    return float4(shafts, 0.0);
}
