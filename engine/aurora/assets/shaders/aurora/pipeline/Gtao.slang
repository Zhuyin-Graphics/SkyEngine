#include <aurora/pipeline/GtaoPass.slangh>

static const float GTAO_PI = 3.14159265359;

float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

float3 ReconstructViewPos(float2 pixel, float depth)
{
    float2 uv = (pixel + 0.5) * gGtao.viewport.zw;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 h = mul(gGtao.inverseProjection, float4(ndc, depth, 1.0));
    return h.xyz / max(abs(h.w), 1e-5);
}

float GtaoHash(float2 p)
{
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float4 FSGtao(float4 position : SV_Position) : SV_Target
{
    int2 pixel = int2(position.xy);
    int2 maxPx = int2(max(gGtao.viewport.xy - 1.0, float2(0.0, 0.0)));
    float depth = gGtaoDepth.Load(int3(clamp(pixel, int2(0, 0), maxPx), 0));
    bool reverseZ = gGtao.params.w > 0.5;
    float skyDepth = reverseZ ? 0.0 : 1.0;
    if (abs(depth - skyDepth) < 1e-6)
        return float4(1.0, -1.0, 0.0, 1.0);

    float3 centerPos = ReconstructViewPos(float2(pixel), depth);
    float depthL = gGtaoDepth.Load(int3(clamp(pixel + int2(-1, 0), int2(0, 0), maxPx), 0));
    float depthR = gGtaoDepth.Load(int3(clamp(pixel + int2(1, 0), int2(0, 0), maxPx), 0));
    float depthU = gGtaoDepth.Load(int3(clamp(pixel + int2(0, -1), int2(0, 0), maxPx), 0));
    float depthD = gGtaoDepth.Load(int3(clamp(pixel + int2(0, 1), int2(0, 0), maxPx), 0));
    float3 dX = abs(depthR - depth) < abs(depth - depthL)
        ? (ReconstructViewPos(float2(pixel + int2(1, 0)), depthR) - centerPos)
        : (centerPos - ReconstructViewPos(float2(pixel + int2(-1, 0)), depthL));
    float3 dY = abs(depthD - depth) < abs(depth - depthU)
        ? (ReconstructViewPos(float2(pixel + int2(0, 1)), depthD) - centerPos)
        : (centerPos - ReconstructViewPos(float2(pixel + int2(0, -1)), depthU));
    float3 viewNormal = normalize(cross(dX, dY));
    float3 viewDir = normalize(-centerPos);
    if (dot(viewNormal, viewDir) < 0.0)
        viewNormal = -viewNormal;

    float radius = max(gGtao.params.x, 0.05);
    float falloff = max(gGtao.params.z, 0.1);
    float maxScreenR = max(gGtao.sampling.z, 4.0);
    float projScale = gGtao.viewport.y * 0.5 / max(abs(centerPos.z), 0.1);
    float screenRadius = clamp(radius * projScale, 2.0, maxScreenR);

    uint dirs = clamp((uint)gGtao.sampling.x, 1u, 8u);
    uint steps = clamp((uint)gGtao.sampling.y, 1u, 8u);
    // Temporal phase offset lets TSAA accumulate horizon directions across frames without static pattern noise.
    float angleOffset = frac(GtaoHash(float2(pixel)) + gGtao.sampling.w) * GTAO_PI;

    float visibilitySum = 0.0;
    float halfPi = 0.5 * GTAO_PI;
    for (uint d = 0; d < dirs; ++d) {
        float phi = angleOffset + (float(d) / float(dirs)) * GTAO_PI;
        float2 dir2 = float2(cos(phi), sin(phi));
        // Screen +Y maps to view -Y in ReconstructViewPos.
        float3 sliceDir = float3(dir2.x, -dir2.y, 0.0);
        float3 planeNormal = normalize(cross(sliceDir, viewDir));
        float3 orthoDir = cross(viewDir, planeNormal);
        float3 projNormal = viewNormal - planeNormal * dot(viewNormal, planeNormal);
        float projLen = length(projNormal);
        float n = projLen > 1e-4 ? clamp(atan2(dot(projNormal, orthoDir), dot(projNormal, viewDir)), -halfPi + 0.01, halfPi - 0.01) : 0.0;
        float tangentNeg = n - halfPi;
        float tangentPos = n + halfPi;
        float hNeg = tangentNeg;
        float hPos = tangentPos;

        for (uint s = 1; s <= steps; ++s) {
            float stepPx = (float(s) / float(steps)) * screenRadius;
            for (int side = -1; side <= 1; side += 2) {
                float2 samplePx = clamp(float2(pixel) + dir2 * (stepPx * float(side)), float2(0.0, 0.0), gGtao.viewport.xy - 1.0);
                float sDepth = gGtaoDepth.Load(int3(int2(samplePx), 0));
                if (abs(sDepth - skyDepth) < 1e-6)
                    continue;
                float3 sPos = ReconstructViewPos(samplePx, sDepth);
                float3 delta = sPos - centerPos;
                float dist = length(delta);
                if (dist <= 1e-4 || dist >= radius)
                    continue;
                // Soft thickness falloff prevents foreground silhouettes from casting dark halos onto distant geometry.
                float weight = saturate(1.0 - pow(dist / radius, falloff));
                float3 deltaDir = delta / dist;
                float elev = acos(clamp(dot(deltaDir, viewDir), -1.0, 1.0));
                if (side > 0) {
                    float candidate = lerp(tangentPos, elev, weight);
                    hPos = min(hPos, candidate);
                } else {
                    float candidate = lerp(tangentNeg, -elev, weight);
                    hNeg = max(hNeg, candidate);
                }
            }
        }

        hNeg = clamp(hNeg, tangentNeg, 0.0);
        hPos = clamp(hPos, 0.0, tangentPos);
        float sinN = sin(n);
        float cosN = cos(n);
        float arcInt = 0.25 * (-cos(2.0 * hNeg - n) + cosN + 2.0 * hNeg * sinN)
                     + 0.25 * (-cos(2.0 * hPos - n) + cosN + 2.0 * hPos * sinN);
        float fullArc = max(cosN + n * sinN, 1e-4);
        visibilitySum += saturate(arcInt / fullArc);
    }

    float ao = saturate(visibilitySum / float(dirs));
    ao = pow(ao, max(gGtao.params.y, 0.0));
    float linearDepth = abs(centerPos.z);

    // Short-range directional contact shadows ground fine geometry where CSM shadow bias leaks.
    float contactStrength = saturate(gGtao.sunContact.w);
    if (contactStrength > 0.001 && linearDepth < 34.0) {
        float3 sunDirView = normalize(gGtao.sunContact.xyz);
        float sunFacing = smoothstep(0.02, 0.25, dot(viewNormal, sunDirView));
        if (sunFacing > 0.001) {
            float rayLen = lerp(0.24, 0.52, saturate(linearDepth / 24.0));
            float rayJitter = frac(GtaoHash(float2(pixel) + float2(17.3, 9.1)) + gGtao.sampling.w);
            float occluded = 0.0;
            for (uint cs = 0u; cs < 8u; ++cs) {
                float u = (float(cs) + 0.35 + rayJitter * 0.65) / 8.0;
                float3 sampleView = centerPos + sunDirView * (rayLen * u);
                float4 clip = mul(gGtao.projection, float4(sampleView, 1.0));
                if (clip.w <= 1e-5)
                    break;
                float2 ndc = clip.xy / clip.w;
                float2 suv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
                if (any(suv <= 0.002) || any(suv >= 0.998))
                    break;
                int2 spx = clamp(int2(suv * gGtao.viewport.xy), int2(0, 0), maxPx);
                float sDepth = gGtaoDepth.Load(int3(spx, 0));
                if (abs(sDepth - skyDepth) < 1e-6)
                    continue;
                float3 hitView = ReconstructViewPos(float2(spx), sDepth);
                // Camera looks down -Z in view space, so a closer occluder has hitView.z > sampleView.z.
                float dz = hitView.z - sampleView.z;
                float thickness = lerp(0.11, 0.24, saturate(linearDepth / 22.0));
                if (dz > 0.009 && dz < thickness) {
                    occluded = max(occluded, 1.0 - u * 0.55);
                    if (occluded >= 0.92)
                        break;
                }
            }
            float contactFade = (1.0 - smoothstep(18.0, 34.0, linearDepth)) * sunFacing;
            ao *= lerp(1.0, 1.0 - occluded * contactStrength, contactFade);
        }
    }

    // Fade horizon AO out at far open-world distances so aerial silhouettes stay clean.
    float distFade = 1.0 - smoothstep(80.0, 260.0, linearDepth);
    ao = lerp(1.0, max(ao, 0.38), distFade);
    return float4(ao, linearDepth, 0.0, 1.0);
}

float4 FSComposite(float4 position : SV_Position) : SV_Target
{
    int2 pixel = int2(position.xy);
    int2 maxPx = int2(max(gGtao.viewport.xy - 1.0, float2(0.0, 0.0)));
    float2 centerSample = gGtaoAo.Load(int3(clamp(pixel, int2(0, 0), maxPx), 0)).rg;
    float centerLinZ = centerSample.y;
    if (centerLinZ < 0.0)
        return float4(1.0, 1.0, 1.0, 1.0);

    // 5x5 linear view-space depth bilateral filter suppresses stochastic AO grain while preserving contact silhouettes.
    static const float kGauss[5] = {0.0625, 0.25, 0.375, 0.25, 0.0625};
    float depthSigma = max(centerLinZ * 0.055, 0.08);
    float aoSum = 0.0;
    float wSum = 0.0;
    for (int y = -2; y <= 2; ++y) {
        float wy = kGauss[y + 2];
        for (int x = -2; x <= 2; ++x) {
            int2 p = clamp(pixel + int2(x, y), int2(0, 0), maxPx);
            float2 s = gGtaoAo.Load(int3(p, 0)).rg;
            if (s.y < 0.0)
                continue;
            float depthW = exp(-abs(s.y - centerLinZ) / depthSigma);
            float w = wy * kGauss[x + 2] * depthW;
            aoSum += s.x * w;
            wSum += w;
        }
    }
    float filteredAo = wSum > 1e-5 ? (aoSum / wSum) : centerSample.x;
    return float4(filteredAo, filteredAo, filteredAo, 1.0);
}
