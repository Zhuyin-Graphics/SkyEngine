// Created on 2026/12/19.
#include <water/WaterFftVerticalPass.slangh>

static const float WATER_PI = 3.14159265359;
static const uint  FFT_N    = 256u;
static const uint  FFT_LOGN = 8u;

groupshared float4 gsBuf0[FFT_N];
groupshared float4 gsBuf1[FFT_N];

float2 ComplexMul(float2 a, float2 b)
{
    return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

uint BitRev8(uint x)
{
    x = ((x & 0x55u) << 1u) | ((x >> 1u) & 0x55u);
    x = ((x & 0x33u) << 2u) | ((x >> 2u) & 0x33u);
    x = ((x & 0x0Fu) << 4u) | ((x >> 4u) & 0x0Fu);
    return x;
}

void RunIfft1D(uint tid)
{
    uint halfTid = tid & 127u;
    bool useBuf1 = tid >= 128u;
    for (uint s = 0u; s < FFT_LOGN; ++s) {
        uint  halfSize = 1u << s;
        uint  group    = halfTid >> s;
        uint  j        = halfTid & (halfSize - 1u);
        uint  idx0     = (group << (s + 1u)) + j;
        uint  idx1     = idx0 + halfSize;
        float angle    = (WATER_PI * (float)j) / (float)halfSize;
        float twIm;
        float twRe;
        sincos(angle, twIm, twRe);
        float2 tw = float2(twRe, twIm);
        if (!useBuf1) {
            float4 a     = gsBuf0[idx0];
            float4 b     = gsBuf0[idx1];
            float4 t     = float4(ComplexMul(b.xy, tw), ComplexMul(b.zw, tw));
            gsBuf0[idx0] = a + t;
            gsBuf0[idx1] = a - t;
        } else {
            float4 a     = gsBuf1[idx0];
            float4 b     = gsBuf1[idx1];
            float4 t     = float4(ComplexMul(b.xy, tw), ComplexMul(b.zw, tw));
            gsBuf1[idx0] = a + t;
            gsBuf1[idx1] = a - t;
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(256, 1, 1)]
void CSMain(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID)
{
    uint c   = groupId.x;
    uint x   = groupId.y;
    uint y   = localId.x;
    uint rev = BitRev8(y);
    int  inX = (int)(c * FFT_N + x);

    gsBuf0[rev] = gFftTemp0.Load(int3(inX, (int)y, 0));
    gsBuf1[rev] = gFftTemp1.Load(int3(inX, (int)y, 0));
    GroupMemoryBarrierWithGroupSync();

    RunIfft1D(y);

    float4 b0        = gsBuf0[y];
    float4 b1        = gsBuf1[y];
    float  lambda    = (c == 0u) ? gWaterFftVert.lambdas.x : ((c == 1u) ? gWaterFftVert.lambdas.y : gWaterFftVert.lambdas.z);
    float  foamBias  = (c == 0u) ? gWaterFftVert.foamBiases.x : ((c == 1u) ? gWaterFftVert.foamBiases.y : gWaterFftVert.foamBiases.z);
    float  foamScale = gWaterFftVert.foamBiases.w;

    float h     = clamp(b0.x, -16.0, 16.0);
    float dDxdz = b0.y * lambda;
    float dx    = clamp(b0.z * lambda, -16.0, 16.0);
    float dz    = clamp(b0.w * lambda, -16.0, 16.0);
    float sx    = b1.x;
    float sz    = b1.y;
    float dDxdx = b1.z * lambda;
    float dDzdz = b1.w * lambda;

    float jxx  = 1.0 + dDxdx;
    float jzz  = 1.0 + dDzdz;
    float J    = jxx * jzz - dDxdz * dDxdz;
    float fold = saturate((foamBias - J) * foamScale);

    float denom   = max(1.0 + dDxdx + dDzdz, 0.35);
    float slopeX  = clamp(sx / denom, -4.0, 4.0);
    float slopeZ  = clamp(sz / denom, -4.0, 4.0);
    float slopeSq = slopeX * slopeX + slopeZ * slopeZ;

    float4 dispOut  = float4(dx, h, dz, fold);
    float4 derivOut = float4(slopeX, slopeZ, fold, slopeSq);
    if (c == 0u) {
        gFftDisp0[uint2(x, y)]  = dispOut;
        gFftDeriv0[uint2(x, y)] = derivOut;
    } else if (c == 1u) {
        gFftDisp1[uint2(x, y)]  = dispOut;
        gFftDeriv1[uint2(x, y)] = derivOut;
    } else {
        gFftDisp2[uint2(x, y)]  = dispOut;
        gFftDeriv2[uint2(x, y)] = derivOut;
    }
}
