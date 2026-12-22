//
// GPU per-instance frustum culling, density LOD thinning, near/far tier split, and indirect draw compaction.
//

#include <vegetation/VegetationCullPass.slangh>

bool AabbIntersectsFrustum(float3 bMin, float3 bMax)
{
    for (uint i = 0u; i < 6u; ++i) {
        float4 p = gCull.frustumPlanes[i];
        float3 v = float3(
            p.x >= 0.0 ? bMax.x : bMin.x,
            p.y >= 0.0 ? bMax.y : bMin.y,
            p.z >= 0.0 ? bMax.z : bMin.z);
        if (dot(p.xyz, v) + p.w < 0.0)
            return false;
    }
    return true;
}

[numthreads(1, 1, 1)]
void CSResetVegetationArgs(uint3 id : SV_DispatchThreadID)
{
    // Indirect record 0 (offset 0): near instanced 3D foliage tier.
    gIndirectArgs[0] = uint(round(gCull.cullCounts.y));
    gIndirectArgs[1] = 0u;
    gIndirectArgs[2] = 0u;
    gIndirectArgs[3] = 0u;
    gIndirectArgs[4] = 0u;

    // Indirect record 1 (offset 20 bytes / 5 uints): far billboard patch tier.
    gIndirectArgs[5] = uint(round(gCull.cullCounts.z));
    gIndirectArgs[6] = 0u;
    gIndirectArgs[7] = 0u;
    gIndirectArgs[8] = 0u;
    gIndirectArgs[9] = 0u;
}

[numthreads(64, 1, 1)]
void CSPopulateAndCullVegetation(uint3 id : SV_DispatchThreadID)
{
    uint candidateCount = uint(round(gCull.cullCounts.x));
    if (id.x >= candidateCount)
        return;

    float4 inst0 = gCandidateInstances[id.x * 2u + 0u]; // xyz = worldPos, w = scale
    float4 inst1 = gCandidateInstances[id.x * 2u + 1u]; // x = yawRad, y = speciesIdx, z = densityScale, w = seedHash01

    float3 pos   = inst0.xyz;
    float  scale = max(inst0.w, 0.05);
    float  dist  = length(pos - gCull.cameraPosHeight.xyz);

    float nearDist = max(gCull.tierParams.x, 1.0);
    float farDist  = max(gCull.tierParams.y, nearDist + 1.0);
    float maxDist  = max(gCull.tierParams.z, farDist + 1.0);
    float fadeW    = max(gCull.tierParams.w, 1.0);

    if (dist >= maxDist)
        return;

    // Conservative per-instance bounds inflated by maxVegetationHeight for frustum culling.
    float  maxH = max(gCull.cameraPosHeight.w, 0.5) * scale;
    float  rad  = max(0.8 * scale, 0.5);
    float3 bMin = float3(pos.x - rad, pos.y - 0.5, pos.z - rad);
    float3 bMax = float3(pos.x + rad, pos.y + maxH, pos.z + rad);
    if (!AabbIntersectsFrustum(bMin, bMax))
        return;

    // Deterministic density LOD thinning beyond near tier using per-instance hash.
    float hash01 = saturate(inst1.w);
    float distT  = saturate((dist - nearDist) / max(maxDist - nearDist, 1.0));
    float keepP  = saturate(inst1.z) * lerp(1.0, 0.25, distT);
    if (hash01 > keepP)
        return;

    // Smooth blended cross-fade between near instanced tier and far merged/billboard tier.
    float nearEnd = nearDist + fadeW;
    if (dist < nearEnd) {
        float nearFade = 1.0 - smoothstep(nearDist, nearEnd, dist);
        if (nearFade > 0.02) {
            uint outIdx = 0u;
            InterlockedAdd(gIndirectArgs[1], 1u, outIdx);
            gVisibleNearInstances[outIdx * 2u + 0u] = inst0;
            gVisibleNearInstances[outIdx * 2u + 1u] = float4(inst1.x, inst1.y, nearFade, inst1.w);
        }
    }

    float farStart = max(0.0, nearDist - fadeW * 0.25);
    if (dist >= farStart) {
        float farIn   = smoothstep(farStart, nearEnd, dist);
        float farOut  = 1.0 - smoothstep(farDist, maxDist, dist);
        float farFade = farIn * farOut;
        if (farFade > 0.02) {
            uint outIdx = 0u;
            InterlockedAdd(gIndirectArgs[6], 1u, outIdx);
            gVisibleFarInstances[outIdx * 2u + 0u] = inst0;
            gVisibleFarInstances[outIdx * 2u + 1u] = float4(inst1.x, inst1.y, farFade, inst1.w);
        }
    }
}
