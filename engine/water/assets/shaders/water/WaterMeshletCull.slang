// Created on 2026/12/22.
#include <water/WaterMeshletCullPass.slangh>

// Cascade UV rotation constants matching WaterDepth.slang / WaterRenderFeature.cpp (+29 deg, -41 deg).
static const float kC1Cos = 0.8746197;
static const float kC1Sin = 0.4848096;
static const float kC2Cos = 0.7547096;
static const float kC2Sin = -0.6560590;

float2 Rotate2D(float2 v, float c, float s)
{
    return float2(v.x * c - v.y * s, v.x * s + v.y * c);
}

[AuroraResource(1, 7, "water/WaterMeshletCullPass.h")]
[[vk::binding(7, 1)]] RWStructuredBuffer<float4> gOutMeshlets
#if !AURORA_TARGET_MSL
    : register(u7, space1)
#endif
;

[AuroraResource(1, 8, "water/WaterMeshletCullPass.h")]
[[vk::binding(8, 1)]] RWStructuredBuffer<uint> gOutIndirectArgs
#if !AURORA_TARGET_MSL
    : register(u8, space1)
#endif
;

[numthreads(1, 1, 1)]
void CSInit(uint3 dispatchId : SV_DispatchThreadID)
{
    if (dispatchId.x != 0u)
        return;
    gOutIndirectArgs[0u] = (uint)(gWaterMeshletParams.indirectAndFlags.x + 0.5);
    gOutIndirectArgs[1u] = 0u;
    gOutIndirectArgs[2u] = 0u;
    gOutIndirectArgs[3u] = 0u;
    gOutIndirectArgs[4u] = 0u;
}

[numthreads(64, 1, 1)]
void CSMain(uint3 dispatchId : SV_DispatchThreadID)
{
    uint tid       = dispatchId.x;
    uint seedIdx   = tid >> 2u;
    uint childIdx  = tid & 3u;
    uint seedCount = (uint)(gWaterMeshletParams.cameraAndCounts.w + 0.5);
    if (seedIdx >= seedCount)
        return;

    float4 w0 = gSeedPatches[seedIdx * 2u];
    float4 w1 = gSeedPatches[seedIdx * 2u + 1u];

    uint  cx    = childIdx & 1u;
    uint  cz    = childIdx >> 1u;
    float mSize = w0.w * 0.5;
    float mMinX = w0.x + (float)cx * mSize;
    float mMinZ = w0.z + (float)cz * mSize;
    float mMaxX = mMinX + mSize;
    float mMaxZ = mMinZ + mSize;
    float elev  = w0.y;

    // Inherit only outer-edge neighbor bits (bits 0..3: coarser stitch, bits 4..7: finer neighbor).
    uint parentMask = (uint)(w1.x + 0.5);
    uint childMask  = 0u;
    if (cx == 0u)
        childMask |= (parentMask & 0x11u);
    else
        childMask |= (parentMask & 0x22u);
    if (cz == 0u)
        childMask |= (parentMask & 0x44u);
    else
        childMask |= (parentMask & 0x88u);

    float verticalPad    = gWaterMeshletParams.boundsAndSettings.x;
    float xzPad          = gWaterMeshletParams.boundsAndSettings.y;
    float meshletSubdiv  = gWaterMeshletParams.boundsAndSettings.z;
    uint  maxOutMeshlets = (uint)(gWaterMeshletParams.boundsAndSettings.w + 0.5);
    bool  fftActive      = gWaterMeshletParams.indirectAndFlags.y > 0.5;
    bool  hizEnabled     = gWaterMeshletParams.indirectAndFlags.z > 0.5;

    float minY = elev - verticalPad;
    float maxY = elev + verticalPad;
    if (fftActive && verticalPad < 4.5) {
        float2 centerXZ = float2(mMinX + mSize * 0.5, mMinZ + mSize * 0.5);
        float3 invL     = gWaterMeshletParams.displayAndFft.yzw;
        float  h0       = gFftDisp0.SampleLevel(gLinearSampler, centerXZ * invL.x, 0.0).y;
        minY            = min(minY, elev + h0 - 1.5);
        maxY            = max(maxY, elev + h0 + 1.5);
    }

    float cMinX = mMinX - xzPad;
    float cMaxX = mMaxX + xzPad;
    float cMinZ = mMinZ - xzPad;
    float cMaxZ = mMaxZ + xzPad;

    // Cull ocean meshlets whose 4 XZ corners all lie strictly inside any active POLAR_FUNNEL seam.
    uint holeCount = min((uint)(gWaterMeshletParams.anomalyHoleCounts.x + 0.5), 4u);
    for (uint h = 0u; h < holeCount; ++h) {
        float4 hole = gWaterMeshletParams.whirlpoolHoles[h];
        if (hole.w <= 0.5)
            continue;
        float innerR = hole.z - xzPad;
        if (innerR <= 0.0)
            continue;
        float innerRSq = innerR * innerR;
        float dx0 = mMinX - hole.x;
        float dx1 = mMaxX - hole.x;
        float dz0 = mMinZ - hole.y;
        float dz1 = mMaxZ - hole.y;
        if ((dx0 * dx0 + dz0 * dz0) < innerRSq &&
            (dx1 * dx1 + dz0 * dz0) < innerRSq &&
            (dx0 * dx0 + dz1 * dz1) < innerRSq &&
            (dx1 * dx1 + dz1 * dz1) < innerRSq) {
            return;
        }
    }

    // Cull ocean meshlets whose 4 XZ corners all lie strictly inside any drawn PLUNGING_RIBBON OBB hole.
    uint bwHoleCount = min((uint)(gWaterMeshletParams.anomalyHoleCounts.y + 0.5), 8u);
    for (uint bh = 0u; bh < bwHoleCount; ++bh) {
        float4 ext = gWaterMeshletParams.breakingHolesExtents[bh];
        if (ext.z <= 0.5)
            continue;
        float innerL = ext.x - xzPad;
        float innerW = ext.y - xzPad;
        if (innerL <= 0.0 || innerW <= 0.0)
            continue;
        float4 pd     = gWaterMeshletParams.breakingHolesPosDir[bh];
        float  dLenSq = dot(pd.zw, pd.zw);
        float2 dir    = dLenSq > 1e-8 ? pd.zw * rsqrt(dLenSq) : float2(1.0, 0.0);
        float2 right  = float2(-dir.y, dir.x);
        float2 c0     = float2(mMinX, mMinZ) - pd.xy;
        float2 c1     = float2(mMaxX, mMinZ) - pd.xy;
        float2 c2     = float2(mMinX, mMaxZ) - pd.xy;
        float2 c3     = float2(mMaxX, mMaxZ) - pd.xy;
        if (abs(dot(c0, right)) < innerL && abs(dot(c0, dir)) < innerW &&
            abs(dot(c1, right)) < innerL && abs(dot(c1, dir)) < innerW &&
            abs(dot(c2, right)) < innerL && abs(dot(c2, dir)) < innerW &&
            abs(dot(c3, right)) < innerL && abs(dot(c3, dir)) < innerW) {
            return;
        }
    }

    // 6-plane frustum culling.
    for (uint i = 0u; i < 6u; ++i) {
        float4 p  = gWaterMeshletParams.frustumPlanes[i];
        float  px = (p.x >= 0.0) ? cMaxX : cMinX;
        float  py = (p.y >= 0.0) ? maxY : minY;
        float  pz = (p.z >= 0.0) ? cMaxZ : cMinZ;
        if (p.x * px + p.y * py + p.z * pz + p.w < 0.0)
            return;
    }

    // Conservative Hi-Z occlusion culling (skip whenever any corner is behind near plane or footprint exceeds mip cap).
    if (hizEnabled) {
        float hizW     = gWaterMeshletParams.hizInfo.x;
        float hizH     = gWaterMeshletParams.hizInfo.y;
        int   maxMip   = (int)(gWaterMeshletParams.hizInfo.z + 0.5);
        bool  isRev    = gWaterMeshletParams.hizInfo.w > 0.5;
        float displayZ = gWaterMeshletParams.displayAndFft.x;

        bool   canTest  = true;
        float2 uvMin    = float2(1.0, 1.0);
        float2 uvMax    = float2(0.0, 0.0);
        float  nearZ    = isRev ? 0.0 : 1.0;

        for (uint corner = 0u; corner < 8u; ++corner) {
            float3 worldCorner = float3((corner & 1u) != 0u ? cMaxX : cMinX,
                                        (corner & 2u) != 0u ? maxY : minY,
                                        (corner & 4u) != 0u ? cMaxZ : cMinZ);
            float4 clip        = mul(gWaterMeshletParams.viewProjection, float4(worldCorner, 1.0));
            if (clip.w <= 0.05) {
                canTest = false;
                break;
            }
            float3 ndc = clip.xyz / clip.w;
            if (ndc.z < 0.0 || ndc.z > 1.0) {
                canTest = false;
                break;
            }
            float2 uv = saturate(float2(ndc.x * 0.5 + 0.5, (ndc.y * displayZ) * 0.5 + 0.5));
            uvMin     = min(uvMin, uv);
            uvMax     = max(uvMax, uv);
            nearZ     = isRev ? max(nearZ, ndc.z) : min(nearZ, ndc.z);
        }

        if (canTest) {
            float2 rectTexels = (uvMax - uvMin) * float2(hizW, hizH);
            float  maxSpan    = max(rectTexels.x, rectTexels.y);
            if (maxSpan <= (float)(1u << (uint)maxMip)) {
                int mip  = clamp((int)ceil(log2(max(maxSpan, 1.0))), 0, maxMip);
                int mipW = max((int)hizW >> mip, 1);
                int mipH = max((int)hizH >> mip, 1);
                int x0   = clamp((int)floor(uvMin.x * (float)mipW), 0, mipW - 1);
                int y0   = clamp((int)floor(uvMin.y * (float)mipH), 0, mipH - 1);
                int x1   = clamp((int)floor(uvMax.x * (float)mipW), 0, mipW - 1);
                int y1   = clamp((int)floor(uvMax.y * (float)mipH), 0, mipH - 1);
                if (x1 - x0 <= 1 && y1 - y0 <= 1) {
                    float d00  = gHiZDepth.Load(int3(x0, y0, mip));
                    float d10  = gHiZDepth.Load(int3(x1, y0, mip));
                    float d01  = gHiZDepth.Load(int3(x0, y1, mip));
                    float d11  = gHiZDepth.Load(int3(x1, y1, mip));
                    float occZ = isRev ? min(min(d00, d10), min(d01, d11)) : max(max(d00, d10), max(d01, d11));
                    if (isRev ? (nearZ < occZ - 1e-4) : (nearZ > occZ + 1e-4))
                        return;
                }
            }
        }
    }

    uint outIdx = 0u;
    InterlockedAdd(gOutIndirectArgs[1u], 1u, outIdx);
    if (outIdx < maxOutMeshlets) {
        gOutMeshlets[outIdx * 2u]      = float4(mMinX, elev, mMinZ, mSize);
        gOutMeshlets[outIdx * 2u + 1u] = float4(mSize, (float)childMask, meshletSubdiv, 1.0);
    }
}
