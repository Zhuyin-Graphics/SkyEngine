//
// GPU-driven clipmap block frustum culling, tile-LOD residency lookup, and indirect draw compaction.
//

#include <terrain/TerrainCullPass.slangh>

uint HashTileLod(int tx, int tz, uint lod, uint mask)
{
    uint h = (asuint(tx) * 73856093u) ^ (asuint(tz) * 19349663u) ^ (lod * 83492791u);
    h ^= (h >> 16u);
    return h & mask;
}

bool LookupTileEntry(int tx, int tz, uint lod, uint capacity, out float2 minMaxY)
{
    minMaxY = float2(0.0, 0.0);
    if (capacity == 0u)
        return false;
    uint mask = capacity - 1u;
    uint slot = HashTileLod(tx, tz, lod, mask);
    for (uint probe = 0u; probe < 32u; ++probe) {
        uint base = ((slot + probe) & mask) * 3u;
        float4 t0 = gTileTable[base + 0u];
        if (t0.w < 0.5)
            return false;
        if (int(round(t0.x)) == tx && int(round(t0.y)) == tz && uint(round(t0.z)) == lod) {
            float4 t2 = gTileTable[base + 2u];
            minMaxY   = t2.xy;
            return true;
        }
    }
    return false;
}

bool LookupAnyResidentTile(int tx, int tz, uint preferredLod, uint lodCount, uint capacity, out float2 minMaxY)
{
    if (LookupTileEntry(tx, tz, preferredLod, capacity, minMaxY))
        return true;
    for (uint d = 1u; d < lodCount; ++d) {
        if (preferredLod >= d && LookupTileEntry(tx, tz, preferredLod - d, capacity, minMaxY))
            return true;
        if (preferredLod + d < lodCount && LookupTileEntry(tx, tz, preferredLod + d, capacity, minMaxY))
            return true;
    }
    minMaxY = float2(0.0, 0.0);
    return false;
}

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
void CSResetArgs(uint3 id : SV_DispatchThreadID)
{
    gIndirectArgs[0] = uint(round(gCull.cullParams.z)); // indexCount
    gIndirectArgs[1] = 0u;                              // instanceCount
    gIndirectArgs[2] = 0u;                              // firstIndex
    gIndirectArgs[3] = 0u;                              // vertexOffset
    gIndirectArgs[4] = 0u;                              // firstInstance
}

[numthreads(64, 1, 1)]
void CSCullBlocks(uint3 id : SV_DispatchThreadID)
{
    uint candidateCount = uint(round(gCull.cullParams.x));
    if (id.x >= candidateCount)
        return;

    float4 b0 = gCandidateBlocks[id.x * 2u + 0u];
    float4 b1 = gCandidateBlocks[id.x * 2u + 1u];

    float blockQuads = gCull.cullParams.y;
    float blockWorld = blockQuads * b0.z;
    float minX       = b0.x;
    float minZ       = b0.y;
    float maxX       = minX + blockWorld;
    float maxZ       = minZ + blockWorld;

    float tileWorld = max(gCull.terrainOrigin.w, 1e-3);
    int minTx = int(floor((minX - gCull.terrainOrigin.x) / tileWorld));
    int maxTx = int(floor((maxX - 1e-3 - gCull.terrainOrigin.x) / tileWorld));
    int minTz = int(floor((minZ - gCull.terrainOrigin.z) / tileWorld));
    int maxTz = int(floor((maxZ - 1e-3 - gCull.terrainOrigin.z) / tileWorld));

    uint capacity     = uint(round(gCull.cullParams.w));
    uint lodCount     = max(1u, uint(round(gCull.lodParams.x)));
    uint preferredLod = min(uint(round(b1.w)), lodCount - 1u);

    bool  anyResident = false;
    float minY        = 1e30;
    float maxY        = -1e30;

    // Stride cleanly across extreme coarse blocks (e.g. 4km-8km rings) while keeping <= 16-tile spans exact.
    int rawSpanX = max(0, maxTx - minTx);
    int rawSpanZ = max(0, maxTz - minTz);
    int stepX    = max(1, (rawSpanX + 16) / 16);
    int stepZ    = max(1, (rawSpanZ + 16) / 16);
    for (int tz = minTz; tz <= maxTz; tz += stepZ) {
        for (int tx = minTx; tx <= maxTx; tx += stepX) {
            float2 tileMinMax;
            if (LookupAnyResidentTile(tx, tz, preferredLod, lodCount, capacity, tileMinMax)) {
                anyResident = true;
                minY        = min(minY, tileMinMax.x);
                maxY        = max(maxY, tileMinMax.y);
            }
        }
    }

    if (!anyResident)
        return;

    float3 aabbMin = float3(minX, minY - gCull.lodParams.y, minZ);
    float3 aabbMax = float3(maxX, maxY + 1.0, maxZ);
    if (!AabbIntersectsFrustum(aabbMin, aabbMax))
        return;

    uint outIdx = 0u;
    InterlockedAdd(gIndirectArgs[1], 1u, outIdx);
    gVisibleBlocks[outIdx * 2u + 0u] = b0;
    gVisibleBlocks[outIdx * 2u + 1u] = b1;
}
