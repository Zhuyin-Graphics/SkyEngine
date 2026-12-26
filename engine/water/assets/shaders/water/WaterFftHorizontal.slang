// Created on 2026/12/19.
#include <water/WaterFftHorizontalPass.slangh>

static const float WATER_PI = 3.14159265359;
static const float WATER_G  = 9.81;
static const uint  FFT_N    = 256u;
static const uint  FFT_LOGN = 8u;

groupshared float4 gsBuf0[FFT_N];
groupshared float4 gsBuf1[FFT_N];

uint PcgHash(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float2 BoxMullerGaussian(int ix, int iz, uint seed)
{
    uint h0   = PcgHash(asuint(ix) ^ PcgHash(asuint(iz) + seed * 1664525u));
    uint h1   = PcgHash(h0 + 1013904223u);
    float u1  = max((float)(h0 & 0x00FFFFFFu) * (1.0 / 16777216.0), 1e-6);
    float u2  = (float)(h1 & 0x00FFFFFFu) * (1.0 / 16777216.0);
    float mag = sqrt(-2.0 * log(u1));
    float s;
    float c;
    sincos(2.0 * WATER_PI * u2, s, c);
    return float2(mag * c, mag * s);
}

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

float GetCascadeLength(uint c)
{
    if (c == 0u)
        return max(gWaterFftHoriz.cascadeLengths.x, 0.5);
    if (c == 1u)
        return max(gWaterFftHoriz.cascadeLengths.y, 0.5);
    return max(gWaterFftHoriz.cascadeLengths.z, 0.5);
}

float2 GetCascadeWind(uint c)
{
    if (c == 0u)
        return gWaterFftHoriz.cascadeWindXY01.xy;
    if (c == 1u)
        return gWaterFftHoriz.cascadeWindXY01.zw;
    return gWaterFftHoriz.cascadeWindXY2AndEnv.xy;
}

float2 EvalH0(uint c, int ix, int iz, float patchLength, float dk)
{
    if ((ix == 0 && iz == 0) || ix == -128 || iz == -128)
        return float2(0.0, 0.0);

    float2 kVec = float2((float)ix, (float)iz) * dk;
    float  k    = length(kVec);
    if (k <= 1e-6)
        return float2(0.0, 0.0);

    float kMin           = (c == 0u) ? gWaterFftHoriz.cascadeKMin.x : ((c == 1u) ? gWaterFftHoriz.cascadeKMin.y : gWaterFftHoriz.cascadeKMin.z);
    float kMax           = (c == 0u) ? gWaterFftHoriz.cascadeKMax.x : ((c == 1u) ? gWaterFftHoriz.cascadeKMax.y : gWaterFftHoriz.cascadeKMax.z);
    float seed           = (c == 0u) ? gWaterFftHoriz.cascadeSeeds.x : ((c == 1u) ? gWaterFftHoriz.cascadeSeeds.y : gWaterFftHoriz.cascadeSeeds.z);
    float amplitudeScale = (c == 0u) ? gWaterFftHoriz.cascadeAmpScales.x : ((c == 1u) ? gWaterFftHoriz.cascadeAmpScales.y : gWaterFftHoriz.cascadeAmpScales.z);
    float dirAlign       = saturate((c == 0u) ? gWaterFftHoriz.cascadeDirAligns.x : ((c == 1u) ? gWaterFftHoriz.cascadeDirAligns.y : gWaterFftHoriz.cascadeDirAligns.z));
    float kNyq           = (WATER_PI * (float)FFT_N) / patchLength;
    float kNyqStart      = kNyq * 0.78;
    float kNyqEnd        = kNyq * 0.98;
    float lowMask        = (kMin > 0.0) ? smoothstep(kMin * 0.85, kMin * 1.15, k) : 1.0;
    float highMask       = 1.0 - smoothstep(kMax * 0.85, kMax * 1.15, k);
    float nyqMask        = 1.0 - smoothstep(kNyqStart, kNyqEnd, k);
    float bandMask       = lowMask * highMask * nyqMask;
    if (bandMask <= 1e-5)
        return float2(0.0, 0.0);

    float  windSpeed = max(gWaterFftHoriz.cascadeWindXY2AndEnv.z, 1.0);
    float  fetch     = max(gWaterFftHoriz.cascadeLengths.w, 100.0);
    float2 windDir   = GetCascadeWind(c);
    float  wdLenSq   = dot(windDir, windDir);
    windDir          = (wdLenSq > 1e-6) ? (windDir * rsqrt(wdLenSq)) : float2(1.0, 0.0);

    float kCap    = k / 370.0;
    float omega   = sqrt(WATER_G * k * (1.0 + kCap * kCap));
    float omegaP  = 22.0 * pow((WATER_G * WATER_G) / max(windSpeed * fetch, 1.0), 1.0 / 3.0);
    float alpha   = 0.076 * pow((windSpeed * windSpeed) / max(fetch * WATER_G, 1.0), 0.22);
    float sigma   = (omega <= omegaP) ? 0.07 : 0.09;
    float delta   = (omega - omegaP) / max(sigma * omegaP, 1e-4);
    float r       = exp(-0.5 * delta * delta);
    float omP5    = max(omega * omega * omega * omega * omega, 1e-6);
    float ratio   = omegaP / max(omega, 1e-4);
    float r2      = ratio * ratio;
    float sJons   = (alpha * WATER_G * WATER_G / omP5) * exp(-1.25 * r2 * r2) * pow(3.3, r);
    float sIso    = sJons * (WATER_G / max(2.0 * omega * k, 1e-6));
    float capLift = 1.0 + 0.22 * pow(max(k - 1.5, 0.0), 1.15);
    sIso *= min(capLift, 5.5);
    if (c == 0u) {
        float swD = (k - 0.085) / 0.065;
        sIso *= 1.0 + 0.40 * exp(-0.5 * swD * swD);
    }

    float cosT   = dot(kVec / k, windDir);
    float cosPow = cosT * cosT;
    float dTheta = lerp(1.0 / (2.0 * WATER_PI),
                        (1.0 / (0.56 * WATER_PI)) * (cosPow * (0.35 + 0.65 * abs(cosT))) * (cosT > 0.0 ? 1.0 : 0.16),
                        dirAlign);

    float  amp = sqrt(max(sIso * dTheta * dk * dk, 0.0)) * bandMask * amplitudeScale;
    float2 xi  = BoxMullerGaussian(ix, iz, (uint)(seed + 0.5));
    return xi * (amp * 0.70710678);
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
void CSInitSpectrum(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID)
{
    uint  c           = groupId.x;
    uint  m           = localId.x;
    uint  n           = groupId.y;
    int   kxIdx       = (m < 128u) ? (int)m : ((int)m - 256);
    int   kzIdx       = (n < 128u) ? (int)n : ((int)n - 256);
    float patchLength = GetCascadeLength(c);
    float dk          = (2.0 * WATER_PI) / patchLength;

    float4 packed = float4(0.0, 0.0, 0.0, 0.0);
    if (!((m == 0u && n == 0u) || m == 128u || n == 128u)) {
        float2 h0Pos = EvalH0(c, kxIdx, kzIdx, patchLength, dk);
        float2 h0Neg = EvalH0(c, -kxIdx, -kzIdx, patchLength, dk);
        packed       = float4(h0Pos.x, h0Pos.y, h0Neg.x, -h0Neg.y);
    }
    gFftH0Out[uint2(c * FFT_N + m, n)] = packed;
}

[numthreads(256, 1, 1)]
void CSMain(uint3 groupId : SV_GroupID, uint3 localId : SV_GroupThreadID)
{
    uint  c           = groupId.x;
    uint  m           = localId.x;
    uint  n           = groupId.y;
    int   kxIdx       = (m < 128u) ? (int)m : ((int)m - 256);
    int   kzIdx       = (n < 128u) ? (int)n : ((int)n - 256);
    float patchLength = GetCascadeLength(c);
    float dk          = (2.0 * WATER_PI) / patchLength;
    float timeSec     = gWaterFftHoriz.cascadeWindXY2AndEnv.w;
    float speedScale  = gWaterFftHoriz.cascadeAmpScales.w;

    float2 kVec   = float2((float)kxIdx, (float)kzIdx) * dk;
    float  k      = length(kVec);
    float2 hTilde = float2(0.0, 0.0);

    if (!((m == 0u && n == 0u) || m == 128u || n == 128u) && k > 1e-6) {
        float4 h0    = gFftH0In.Load(int3((int)(c * FFT_N + m), (int)n, 0));
        float  kCap  = k / 370.0;
        float  omega = sqrt(WATER_G * k * (1.0 + kCap * kCap));
        float  phase = omega * speedScale * timeSec;
        float  sp;
        float  cp;
        sincos(phase, sp, cp);
        hTilde = 0.70710678 * (ComplexMul(h0.xy, float2(cp, sp)) + ComplexMul(h0.zw, float2(cp, -sp)));
    }

    float invK = (k > 1e-6) ? (1.0 / k) : 0.0;
    float kx   = kVec.x;
    float kz   = kVec.y;

    float4 buf0 = float4(
        ComplexMul(float2(1.0, -(kx * kz) * invK), hTilde),
        ComplexMul(float2(-kz * invK, kx * invK), hTilde));
    float4 buf1 = float4(
        ComplexMul(float2(-kz, kx), hTilde),
        ComplexMul(float2(-(kx * kx) * invK, -(kz * kz) * invK), hTilde));

    uint rev    = BitRev8(m);
    gsBuf0[rev] = buf0;
    gsBuf1[rev] = buf1;
    GroupMemoryBarrierWithGroupSync();

    RunIfft1D(m);

    uint outX                 = c * FFT_N + m;
    gFftTemp0[uint2(outX, n)] = gsBuf0[m];
    gFftTemp1[uint2(outX, n)] = gsBuf1[m];
}
