// Created on 2026/12/22.
#include <water/WaterHiZPass.slangh>

groupshared float sMip1[8][8];
groupshared float sMip2[4][4];
groupshared float sMip3[2][2];

float ReduceDepth(float a, float b, bool rev)
{
    return rev ? min(a, b) : max(a, b);
}

[numthreads(8, 8, 1)]
void CSBuildBase(uint3 dispatchId : SV_DispatchThreadID)
{
    uint dstW = max((uint)(gWaterHiZ.dimsAndMode.z + 0.5), 1u);
    uint dstH = max((uint)(gWaterHiZ.dimsAndMode.w + 0.5), 1u);
    if (dispatchId.x >= dstW || dispatchId.y >= dstH)
        return;

    uint srcW  = max((uint)(gWaterHiZ.dimsAndMode.x + 0.5), 1u);
    uint srcH  = max((uint)(gWaterHiZ.dimsAndMode.y + 0.5), 1u);
    bool isRev = gWaterHiZ.flags.x > 0.5;

    uint x0 = (dispatchId.x * srcW) / dstW;
    uint y0 = (dispatchId.y * srcH) / dstH;
    uint x1 = ((dispatchId.x + 1u) * srcW + dstW - 1u) / dstW;
    uint y1 = ((dispatchId.y + 1u) * srcH + dstH - 1u) / dstH;
    x0      = min(x0, srcW - 1u);
    y0      = min(y0, srcH - 1u);
    x1      = clamp(x1, x0 + 1u, srcW);
    y1      = clamp(y1, y0 + 1u, srcH);

    // Conservative furthest-depth reduction via hardware 2x2 GatherRed (4x fewer texture ops).
    float2 invSrc  = float2(1.0 / (float)srcW, 1.0 / (float)srcH);
    float  reduced = isRev ? 1.0 : 0.0;
    for (uint y = y0; y < y1; y += 2u) {
        float uvY = (float)min(y + 1u, srcH - 1u) * invSrc.y;
        for (uint x = x0; x < x1; x += 2u) {
            float  uvX = (float)min(x + 1u, srcW - 1u) * invSrc.x;
            float4 d4  = gSceneDepth.GatherRed(gDepthSampler, float2(uvX, uvY));
            float  d2  = ReduceDepth(ReduceDepth(d4.x, d4.y, isRev), ReduceDepth(d4.z, d4.w, isRev), isRev);
            reduced    = ReduceDepth(reduced, d2, isRev);
        }
    }
    gDstMip0[dispatchId.xy] = reduced;
}

[numthreads(8, 8, 1)]
void CSMipChain(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID)
{
    bool  isRev = gWaterHiZ.flags.x > 0.5;
    uint  lx    = localId.x;
    uint  ly    = localId.y;
    uint2 p1    = groupId.xy * 8u + localId.xy;
    int2  p0    = int2(p1 * 2u);

    float d00 = gSrcMip0.Load(int3(p0 + int2(0, 0), 0));
    float d10 = gSrcMip0.Load(int3(p0 + int2(1, 0), 0));
    float d01 = gSrcMip0.Load(int3(p0 + int2(0, 1), 0));
    float d11 = gSrcMip0.Load(int3(p0 + int2(1, 1), 0));
    float m1  = ReduceDepth(ReduceDepth(d00, d10, isRev), ReduceDepth(d01, d11, isRev), isRev);

    gDstMip1[p1]  = m1;
    sMip1[ly][lx] = m1;
    GroupMemoryBarrierWithGroupSync();

    if (lx < 4u && ly < 4u) {
        uint2 c  = uint2(lx * 2u, ly * 2u);
        float m2 = ReduceDepth(ReduceDepth(sMip1[c.y][c.x], sMip1[c.y][c.x + 1u], isRev),
                               ReduceDepth(sMip1[c.y + 1u][c.x], sMip1[c.y + 1u][c.x + 1u], isRev),
                               isRev);
        gDstMip2[groupId.xy * 4u + uint2(lx, ly)] = m2;
        sMip2[ly][lx]                             = m2;
    }
    GroupMemoryBarrierWithGroupSync();

    if (lx < 2u && ly < 2u) {
        uint2 c  = uint2(lx * 2u, ly * 2u);
        float m3 = ReduceDepth(ReduceDepth(sMip2[c.y][c.x], sMip2[c.y][c.x + 1u], isRev),
                               ReduceDepth(sMip2[c.y + 1u][c.x], sMip2[c.y + 1u][c.x + 1u], isRev),
                               isRev);
        gDstMip3[groupId.xy * 2u + uint2(lx, ly)] = m3;
        sMip3[ly][lx]                             = m3;
    }
    GroupMemoryBarrierWithGroupSync();

    if (lx == 0u && ly == 0u) {
        float m4 = ReduceDepth(ReduceDepth(sMip3[0][0], sMip3[0][1], isRev),
                               ReduceDepth(sMip3[1][0], sMip3[1][1], isRev),
                               isRev);
        gDstMip4[groupId.xy] = m4;
    }
}
