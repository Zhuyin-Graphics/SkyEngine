#include <aurora/pipeline/GtaoPass.slangh>

static const float GTAO_PI      = 3.14159265359;
static const float GTAO_HALF_PI = 1.57079632679;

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

float GtaoIntegrateArc(float h, float n, float cosN, float sinN)
{
    return 0.25 * (-cos(2.0 * h - n) + cosN + 2.0 * h * sinN);
}

float4 FSGtao(float4 position : SV_Position) : SV_Target
{
    int2 pixel = int2(position.xy);
    int2 maxPx = int2(max(gGtao.viewport.xy - 1.0, float2(0.0, 0.0)));
    float depth = gGtaoDepth.Load(int3(clamp(pixel, int2(0, 0), maxPx), 0));
    bool reverseZ = gGtao.params.w > 0.5;
    float skyDepth = reverseZ ? 0.0 : 1.0;
    // Output (ao, linearViewDepth, geometryMask, 1) so FP16 quantization never confuses far geometry with sky.
    if (abs(depth - skyDepth) < 1e-6)
        return float4(1.0, 0.0, 0.0, 1.0);

    float3 centerPos = ReconstructViewPos(float2(pixel), depth);
    float linearDepth = abs(centerPos.z);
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
    float3 viewDir = normalize(-centerPos);
    float3 nCross = cross(dX, dY);
    float nLen = length(nCross);
    float3 viewNormal = nLen > 1e-6 ? (nCross / nLen) : viewDir;
    if (dot(viewNormal, viewDir) < 0.0)
        viewNormal = -viewNormal;

    float radius = max(gGtao.params.x, 0.05);
    float falloff = max(gGtao.params.z, 0.1);
    float maxScreenR = max(gGtao.sampling.z, 4.0);
    float projScale = gGtao.viewport.y * 0.5 / max(linearDepth, 0.1);
    float screenRadius = clamp(radius * projScale, 2.0, maxScreenR);

    uint dirs = clamp((uint)gGtao.sampling.x, 1u, 8u);
    uint steps = clamp((uint)gGtao.sampling.y, 1u, 8u);
    float angleOffset = GtaoHash(float2(pixel)) * GTAO_PI;

    float visibilitySum = 0.0;
    for (uint d = 0; d < dirs; ++d) {
        float phi = angleOffset + (float(d) / float(dirs)) * GTAO_PI;
        float2 dir2 = float2(cos(phi), sin(phi));
        float3 sliceDir = ReconstructViewPos(float2(pixel) + dir2, depth) - centerPos;
        float3 ortho = sliceDir - viewDir * dot(sliceDir, viewDir);
        float orthoLen = length(ortho);
        float3 T = orthoLen > 1e-6 ? (ortho / orthoLen) : float3(1.0, 0.0, 0.0);
        float3 sliceN = cross(T, viewDir);
        float snLen = length(sliceN);
        float3 P = snLen > 1e-6 ? (sliceN / snLen) : float3(0.0, 0.0, 1.0);
        float3 projN = viewNormal - P * dot(viewNormal, P);
        float projNLen = length(projN);
        float cosN = projNLen > 1e-5 ? clamp(dot(projN / projNLen, viewDir), -1.0, 1.0) : 1.0;
        float signN = dot(projN, T) >= 0.0 ? 1.0 : -1.0;
        float n = signN * acos(cosN);
        float sinN = sin(n);

        float maxHPos = -1.0;
        float maxHNeg = -1.0;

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
                if (dist <= 1e-4)
                    continue;
                float horizonCos = dot(delta / dist, viewDir);
                float weight = saturate(1.0 - pow(dist / radius, falloff));
                horizonCos = lerp(-1.0, horizonCos, weight);
                if (side > 0)
                    maxHPos = max(maxHPos, horizonCos);
                else
                    maxHNeg = max(maxHNeg, horizonCos);
            }
        }

        float hPos = acos(clamp(maxHPos, -1.0, 1.0));
        float hNeg = acos(clamp(maxHNeg, -1.0, 1.0));
        float h1 = max(-hNeg, n - GTAO_HALF_PI);
        float h2 = min(hPos, n + GTAO_HALF_PI);
        float sliceVis = projNLen * (GtaoIntegrateArc(h1, n, cosN, sinN) + GtaoIntegrateArc(h2, n, cosN, sinN));
        visibilitySum += max(sliceVis, 0.0);
    }

    float ao = saturate(visibilitySum / float(dirs));
    ao = pow(ao, max(gGtao.params.y, 0.0));
    float distFade = 1.0 - smoothstep(140.0, 380.0, linearDepth);
    ao = lerp(1.0, max(ao, 0.22), distFade);
    return float4(ao, min(linearDepth, 65000.0), 1.0, 1.0);
}

float4 FSComposite(float4 position : SV_Position) : SV_Target
{
    int2 pixel = int2(position.xy);
    int2 maxPx = int2(max(gGtao.viewport.xy - 1.0, float2(0.0, 0.0)));
    float4 sceneColor = gGtaoColor.Load(int3(clamp(pixel, int2(0, 0), maxPx), 0));
    float3 centerSample = gGtaoAo.Load(int3(clamp(pixel, int2(0, 0), maxPx), 0)).rgb;
    if (centerSample.b < 0.5)
        return sceneColor;
    float centerDepth = centerSample.g;
    float invRefDepth = 1.0 / max(centerDepth, 0.25);

    float aoSum = 0.0;
    float wSum = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            int2 p = clamp(pixel + int2(x, y), int2(0, 0), maxPx);
            float3 s = gGtaoAo.Load(int3(p, 0)).rgb;
            if (s.b < 0.5)
                continue;
            float relDepthDiff = abs(s.g - centerDepth) * invRefDepth;
            float spatialW = (x == 0 && y == 0) ? 4.0 : ((x == 0 || y == 0) ? 2.0 : 1.0);
            float depthW = exp(-relDepthDiff * 24.0);
            float w = spatialW * depthW;
            aoSum += s.r * w;
            wSum += w;
        }
    }
    float filteredAo = wSum > 1e-5 ? (aoSum / wSum) : centerSample.r;
    return float4(sceneColor.rgb * filteredAo, sceneColor.a);
}
