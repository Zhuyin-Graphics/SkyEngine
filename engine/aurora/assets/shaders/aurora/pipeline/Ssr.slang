#include <aurora/pipeline/SsrPass.slangh>

float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

float3 ReconstructWorldPos(float2 uv, float depth)
{
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 h = mul(gSsr.inverseViewProjection, float4(ndc, depth, 1.0));
    return h.xyz / max(abs(h.w), 1e-5);
}

float4 FSSsr(float4 position : SV_Position) : SV_Target
{
    float2 viewport = max(gSsr.viewport.xy, float2(1.0, 1.0));
    int2 pixel = int2(position.xy);
    int2 maxPx = int2(viewport - 1.0);
    float2 uv = (position.xy) / viewport;
    float4 baseColor = gSsrColor.Load(int3(clamp(pixel, int2(0, 0), maxPx), 0));

    float intensity = saturate(gSsr.tuning.z);
    float roughnessCutoff = saturate(gSsr.tuning.w);
    if (intensity <= 1e-4 || roughnessCutoff <= 1e-4)
        return baseColor;

    float depth = gSsrHiZ.SampleLevel(gSsrSampler, uv, 0.0);
    bool reverseZ = gSsr.cameraPosition.w > 0.5;
    float skyDepth = reverseZ ? 0.0 : 1.0;
    if (abs(depth - skyDepth) < 1e-6)
        return baseColor;

    float3 worldPos = ReconstructWorldPos(uv, depth);
    float2 texel = 1.0 / viewport;
    // Discontinuity-aware normal reconstruction avoids silhouette edge spikes.
    float2 uvL = saturate(uv - float2(texel.x, 0.0));
    float2 uvR = saturate(uv + float2(texel.x, 0.0));
    float2 uvU = saturate(uv - float2(0.0, texel.y));
    float2 uvD = saturate(uv + float2(0.0, texel.y));
    float depthL = gSsrHiZ.SampleLevel(gSsrSampler, uvL, 0.0);
    float depthR = gSsrHiZ.SampleLevel(gSsrSampler, uvR, 0.0);
    float depthU = gSsrHiZ.SampleLevel(gSsrSampler, uvU, 0.0);
    float depthD = gSsrHiZ.SampleLevel(gSsrSampler, uvD, 0.0);
    float3 dX = abs(depthR - depth) < abs(depth - depthL)
        ? (ReconstructWorldPos(uvR, depthR) - worldPos)
        : (worldPos - ReconstructWorldPos(uvL, depthL));
    float3 dY = abs(depthD - depth) < abs(depth - depthU)
        ? (ReconstructWorldPos(uvD, depthD) - worldPos)
        : (worldPos - ReconstructWorldPos(uvU, depthU));

    float3 nCross = cross(dX, dY);
    if (dot(nCross, nCross) < 1e-10)
        return baseColor;
    float3 N = normalize(nCross);
    float3 eye = normalize(gSsr.cameraPosition.xyz - worldPos);
    if (dot(N, eye) < 0.0)
        N = -N;

    float3 reflDir = reflect(-eye, N);
    float maxDist = max(gSsr.tuning.x, 1.0);
    float thickness = max(gSsr.tuning.y, 0.01);
    uint maxSteps = clamp((uint)gSsr.viewport.w, 4u, 64u);
    float maxMip = max(gSsr.viewport.z - 1.0, 0.0);

    float4 clipStart = mul(gSsr.viewProjection, float4(worldPos + N * 0.05, 1.0));
    float4 clipEnd = mul(gSsr.viewProjection, float4(worldPos + N * 0.05 + reflDir * maxDist, 1.0));
    if (clipStart.w <= 1e-5)
        return baseColor;
    // Clip rays reflecting toward the camera against the clip-space near plane so NDC Z stays in [0, 1].
    if (!reverseZ && clipEnd.z < 0.0) {
        float tClip = saturate(clipStart.z / max(clipStart.z - clipEnd.z, 1e-6));
        clipEnd = lerp(clipStart, clipEnd, tClip);
    } else if (reverseZ && clipEnd.z > clipEnd.w) {
        float d0 = clipStart.w - clipStart.z;
        float d1 = clipEnd.w - clipEnd.z;
        float tClip = saturate(d0 / max(d0 - d1, 1e-6));
        clipEnd = lerp(clipStart, clipEnd, tClip);
    }
    if (clipEnd.w <= 1e-3) {
        float tClip = saturate((clipStart.w - 1e-3) / max(clipStart.w - clipEnd.w, 1e-6));
        clipEnd = lerp(clipStart, clipEnd, tClip);
    }

    float3 ndcStart = clipStart.xyz / clipStart.w;
    float3 ndcEnd = clipEnd.xyz / clipEnd.w;
    float3 rayStart = float3(ndcStart.x * 0.5 + 0.5, -ndcStart.y * 0.5 + 0.5, ndcStart.z);
    float3 rayEnd   = float3(ndcEnd.x * 0.5 + 0.5, -ndcEnd.y * 0.5 + 0.5, ndcEnd.z);
    float3 rayDelta = rayEnd - rayStart;

    bool hit = false;
    float2 hitUv = uv;
    float hitT = 1.0;
    float mip = min(2.0, maxMip);
    float t = 1.0 / float(maxSteps);

    for (uint stepIdx = 0; stepIdx < maxSteps; ++stepIdx) {
        if (t > 1.0)
            break;
        float3 sampleP = rayStart + rayDelta * t;
        if (any(sampleP.xy < 0.0) || any(sampleP.xy > 1.0) || sampleP.z < 0.0 || sampleP.z > 1.0)
            break;

        float hiZDepth = gSsrHiZ.SampleLevel(gSsrSampler, sampleP.xy, mip);
        bool behind = reverseZ ? (sampleP.z < hiZDepth) : (sampleP.z > hiZDepth);
        if (behind) {
            if (mip <= 0.5) {
                if (abs(hiZDepth - skyDepth) > 1e-5) {
                    float3 hitWorld = ReconstructWorldPos(sampleP.xy, hiZDepth);
                    float3 rayWorld = ReconstructWorldPos(sampleP.xy, sampleP.z);
                    if (length(hitWorld - rayWorld) <= thickness) {
                        hit = true;
                        hitUv = sampleP.xy;
                        hitT = t;
                        break;
                    }
                }
                t += 1.0 / float(maxSteps);
            } else {
                mip = max(mip - 1.0, 0.0);
            }
        } else {
            t += exp2(mip) / float(maxSteps);
            mip = min(mip + 0.5, maxMip);
        }
    }

    if (!hit)
        return baseColor;

    float3 reflColor = gSsrColor.SampleLevel(gSsrSampler, hitUv, 0.0).rgb;
    float NoV = saturate(dot(N, eye));
    float fresnel = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
    float2 edgeDist = min(hitUv, 1.0 - hitUv);
    float edgeFade = saturate(min(edgeDist.x, edgeDist.y) * 8.0);
    float distFade = saturate(1.0 - hitT);
    float roughnessFade = smoothstep(0.0, 1.0, roughnessCutoff);
    float weight = saturate(fresnel * edgeFade * distFade * intensity * roughnessFade);
    return float4(lerp(baseColor.rgb, reflColor, weight), baseColor.a);
}
