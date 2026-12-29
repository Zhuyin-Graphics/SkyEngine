// Created on 2026/12/19.
#include <water/WaterFftMipPass.slangh>

groupshared float4 sMip1[8][8];
groupshared float4 sMip2[4][4];
groupshared float4 sMip3[2][2];

[numthreads(8, 8, 1)]
void CSMain(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID)
{
    uint lx = localId.x;
    uint ly = localId.y;
    uint2 p1 = groupId.xy * 8u + localId.xy;
    int2  p0 = int2(p1 * 2u);

    float4 m1 = (gSrcMip0.Load(int3(p0 + int2(0, 0), 0)) +
                 gSrcMip0.Load(int3(p0 + int2(1, 0), 0)) +
                 gSrcMip0.Load(int3(p0 + int2(0, 1), 0)) +
                 gSrcMip0.Load(int3(p0 + int2(1, 1), 0))) * 0.25;
    gDstMip1[p1]   = m1;
    sMip1[ly][lx]  = m1;
    GroupMemoryBarrierWithGroupSync();

    if (lx < 4u && ly < 4u) {
        uint2  c  = uint2(lx * 2u, ly * 2u);
        float4 m2 = (sMip1[c.y][c.x] + sMip1[c.y][c.x + 1u] +
                     sMip1[c.y + 1u][c.x] + sMip1[c.y + 1u][c.x + 1u]) * 0.25;
        gDstMip2[groupId.xy * 4u + uint2(lx, ly)] = m2;
        sMip2[ly][lx]                             = m2;
    }
    GroupMemoryBarrierWithGroupSync();

    if (lx < 2u && ly < 2u) {
        uint2  c  = uint2(lx * 2u, ly * 2u);
        float4 m3 = (sMip2[c.y][c.x] + sMip2[c.y][c.x + 1u] +
                     sMip2[c.y + 1u][c.x] + sMip2[c.y + 1u][c.x + 1u]) * 0.25;
        gDstMip3[groupId.xy * 2u + uint2(lx, ly)] = m3;
        sMip3[ly][lx]                             = m3;
    }
    GroupMemoryBarrierWithGroupSync();

    if (lx == 0u && ly == 0u) {
        float4 m4 = (sMip3[0][0] + sMip3[0][1] + sMip3[1][0] + sMip3[1][1]) * 0.25;
        gDstMip4[groupId.xy] = m4;
    }
}
