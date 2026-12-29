// Created on 2026/12/17.
#ifndef WATER_DEBUG_VIEW
#define WATER_DEBUG_VIEW 0
#endif
#include <water/WaterDepthPass.slangh>
#define WATER_OCEAN_DEPTH_HELPERS 1
#include "WaterOceanCommon.slangh"

struct VSOut {
    float4 position  : SV_Position;
    float3 worldPos  : TEXCOORD0;
    float3 normal    : TEXCOORD1;
    float  extraFoam : TEXCOORD2;
    float2 uv        : TEXCOORD3;
    float2 fftCoord  : TEXCOORD4;
#if WATER_DEBUG_VIEW
    float4 debugPatchMeta    : TEXCOORD5;
    float4 debugWaveDisp     : TEXCOORD6;
    float4 debugVelAndEnergy : TEXCOORD7;
#endif
};

struct FSOut {
    float4 surfaceData : SV_Target0;
    float4 bodyAux     : SV_Target1;
    float  clipDepth   : SV_Target2;
};

// Evaluates one Gerstner wave using CPU-precomputed constants:
// dirAndKAndPhase = (dirX, dirY, k, phaseOffset - omega * t)
// qAmpAndWa       = (q * amp, amp, q * wa, wa)
void EvalGerstnerPrecomputed(float3 pos,
                             float4 dirAndKAndPhase,
                             float4 qAmpAndWa,
                             float  steepness,
                             inout float3 disp,
                             inout float3 tangentX,
                             inout float3 tangentZ,
                             inout float  crestSum)
{
    if (qAmpAndWa.y <= 1e-5)
        return;
    float phase = dirAndKAndPhase.z * (dirAndKAndPhase.x * pos.x + dirAndKAndPhase.y * pos.z) + dirAndKAndPhase.w;
    float s;
    float c;
    sincos(phase, s, c);

    float qAmp = qAmpAndWa.x;
    float amp  = qAmpAndWa.y;
    float qWa  = qAmpAndWa.z;
    float wa   = qAmpAndWa.w;

    disp += float3(qAmp * dirAndKAndPhase.x * c, amp * s, qAmp * dirAndKAndPhase.y * c);
    float dxdzS = dirAndKAndPhase.x * dirAndKAndPhase.y * qWa * s;
    float dxdxS = dirAndKAndPhase.x * dirAndKAndPhase.x * qWa * s;
    float dzdzS = dirAndKAndPhase.y * dirAndKAndPhase.y * qWa * s;
    tangentX += float3(-dxdxS, dirAndKAndPhase.x * wa * c, -dxdzS);
    tangentZ += float3(-dxdzS, dirAndKAndPhase.y * wa * c, -dzdzS);
    crestSum += max(0.0, s) * steepness;
}

VSOut VSMain(float4 posAndU            : POSITION0,
             float4 normalAndV         : TEXCOORD0,
             float4 patchOriginAndScale : TEXCOORD1,
             float4 patchMeta          : TEXCOORD2)
{
    uint  drawKind = (uint)(gWaterDepthParams.anomalyMeta.x + 0.5);
    uint  bodyType = (uint)(gWaterDepthParams.surfaceLevel.w + 0.5);
    bool  useFft   = (bodyType == 0u) && (gWaterDepthParams.fftCascadeInvLengths.w > 0.5);
    float t        = gWaterDepthParams.windAndTime.w;
    float baseElev = gWaterDepthParams.surfaceLevel.x;

    // Polar funnel whirlpool patch (drawKind == 1): template posAndU.xy = (rRatio, angleRatio).
    if (drawKind == 1u) {
        uint   idx     = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 3u);
        float4 wpGeom  = gWaterDepthParams.whirlpoolGeom[idx];
        float4 wpSpd   = gWaterDepthParams.whirlpoolSeamAndSpeed[idx];
        float  seamR   = wpSpd.x;
        float  overlap = max(0.35, seamR * 0.025);
        float  rRatio  = saturate(posAndU.x);
        float  theta   = posAndU.y * (2.0 * WATER_PI);
        float  radius  = rRatio * (seamR + overlap);
        float2 worldXZ = wpGeom.xy + float2(cos(theta), sin(theta)) * radius;
        float3 refPos  = float3(worldXZ.x, baseElev, worldXZ.y);
        float  camD    = length(refPos - gWaterDepthParams.camera.xyz);

        float3 bDisp = 0.0, bTx = float3(1.0, 0.0, 0.0), bTz = float3(0.0, 0.0, 1.0);
        float  bCrest = 0.0;
        EvalOceanBaseDisplacement(refPos, useFft, bodyType, camD, t, bDisp, bTx, bTz, bCrest);
        WhirlpoolEvalResult wpSum = EvalWhirlpoolFunnelSum(worldXZ, t);
        float3 worldPos = refPos + bDisp * wpSum.fftAttenuation + float3(0.0, wpSum.heightOffset, 0.0);
        float3 baseN    = SafeNormalize3(cross(bTz, bTx), float3(0.0, 1.0, 0.0));
        if (baseN.y < 0.0)
            baseN = -baseN;
        float3 normal   = SafeNormalize3(float3(baseN.x * wpSum.fftAttenuation - wpSum.slopeXZ.x,
                                                max(baseN.y, 0.05),
                                                baseN.z * wpSum.fftAttenuation - wpSum.slopeXZ.y),
                                         float3(0.0, 1.0, 0.0));

        VSOut res;
        res.position  = mul(gWaterDepthParams.viewProjection, float4(worldPos, 1.0));
        res.worldPos  = worldPos;
        res.normal    = normal;
        res.extraFoam = max(bCrest * wpSum.fftAttenuation, wpSum.foam);
        res.uv        = float2(rRatio, posAndU.y);
        res.fftCoord  = worldXZ;
#if WATER_DEBUG_VIEW
        res.debugPatchMeta    = float4(radius, seamR, wpGeom.w, 1.0);
        res.debugWaveDisp     = float4(worldPos - refPos, wpSum.heightOffset);
        res.debugVelAndEnergy = float4(wpSum.mist, wpSum.fftAttenuation, 0.0, 0.0);
#endif
        return res;
    }

    // Plunging ribbon breaking wave patch (drawKind == 2): template posAndU.xy = (u, v).
    if (drawKind == 2u) {
        uint  idx  = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 7u);
        float2 uv  = posAndU.xy;
        float  foamOut = 0.0, lipOut = 0.0;
        float2 baseXZ  = float2(0.0, 0.0);
        float3 worldPos = EvalBreakingWaveRibbonPos(idx, uv, useFft, bodyType, baseElev, t, foamOut, lipOut, baseXZ);

        float  du = 0.006;
        float  dv = 0.005;
        float  dFoam, dLip;
        float2 dBaseXZ;
        float3 pUp = EvalBreakingWaveRibbonPos(idx, float2(min(uv.x + du, 1.0), uv.y), useFft, bodyType, baseElev, t, dFoam, dLip, dBaseXZ);
        float3 pUm = EvalBreakingWaveRibbonPos(idx, float2(max(uv.x - du, 0.0), uv.y), useFft, bodyType, baseElev, t, dFoam, dLip, dBaseXZ);
        float3 pVp = EvalBreakingWaveRibbonPos(idx, float2(uv.x, min(uv.y + dv, 1.0)), useFft, bodyType, baseElev, t, dFoam, dLip, dBaseXZ);
        float3 pVm = EvalBreakingWaveRibbonPos(idx, float2(uv.x, max(uv.y - dv, 0.0)), useFft, bodyType, baseElev, t, dFoam, dLip, dBaseXZ);
        float3 tU  = pUp - pUm;
        float3 tV  = pVp - pVm;
        float3 nRaw = cross(tU, tV);
        float  nLen = dot(nRaw, nRaw);
        float3 normal = nLen > 1e-8 ? nRaw * rsqrt(nLen) : float3(0.0, 1.0, 0.0);

        VSOut res;
        res.position  = mul(gWaterDepthParams.viewProjection, float4(worldPos, 1.0));
        res.worldPos  = worldPos;
        res.normal    = normal;
        res.extraFoam = foamOut;
        res.uv        = uv;
        res.fftCoord  = baseXZ;
#if WATER_DEBUG_VIEW
        float4 timing         = gWaterDepthParams.breakingTiming[idx];
        res.debugPatchMeta    = float4(timing.x, lipOut, timing.y, 2.0);
        res.debugWaveDisp     = float4(0.0, worldPos.y - baseElev, 0.0, 0.0);
        res.debugVelAndEnergy = float4(0.0, 0.0, 0.0, 0.0);
#endif
        return res;
    }

    float3 localPos    = posAndU.xyz;
    float3 localNormal = normalAndV.xyz;
    float2 meshUv      = float2(posAndU.w, normalAndV.w);

    if (patchMeta.w > 0.5) {
        uint   packedMeta = (uint)(patchMeta.y + 0.5);
        uint   stitchMask = packedMeta & 0xFu;
        uint   finerMask  = (packedMeta >> 4u) & 0xFu;
        uint   ix         = (uint)(posAndU.z + 0.5);
        uint   iz         = (uint)(posAndU.w + 0.5);
        uint   nPacked    = max((uint)(patchMeta.z + 0.5), 2u);
        uint   nx         = max(nPacked & 0xFFu, 1u);
        uint   nz         = (nPacked >> 8u) > 0u ? (nPacked >> 8u) : nx;
        float  invNx      = 1.0 / (float)nx;
        float  invNz      = 1.0 / (float)nz;
        float2 baseUv     = posAndU.xy;
        float2 gridUv     = baseUv;

        float morphScale = gWaterDepthParams.bodyMeta.z;
        float morphExp   = max(gWaterDepthParams.bodyMeta.w, 0.5);
        if (morphScale > 0.01) {
            float3 flatPos    = float3(patchOriginAndScale.x + baseUv.x * patchOriginAndScale.w,
                                       patchOriginAndScale.y,
                                       patchOriginAndScale.z + baseUv.y * patchMeta.x);
            float  vDist      = length(flatPos - gWaterDepthParams.camera.xyz);
            float  morphEnd   = max(morphScale * pow(max(patchOriginAndScale.w * 4.0, 0.0625), morphExp), 1e-4);
            float  morphStart = morphEnd * 0.65;
            float  morph      = saturate((vDist - morphStart) / max(morphEnd - morphStart, 1e-4));

            float morphX = morph;
            float morphZ = morph;
            // Watertight seam locks: coarser neighbor snaps odd verts (1.0); finer neighbor keeps edge unmorphed (0.0).
            if ((stitchMask & 1u) != 0u && ix == 0u) morphZ = 1.0;
            if ((stitchMask & 2u) != 0u && ix == nx) morphZ = 1.0;
            if ((stitchMask & 4u) != 0u && iz == 0u) morphX = 1.0;
            if ((stitchMask & 8u) != 0u && iz == nz) morphX = 1.0;
            if ((finerMask & 1u) != 0u && ix == 0u)  morphZ = 0.0;
            if ((finerMask & 2u) != 0u && ix == nx)  morphZ = 0.0;
            if ((finerMask & 4u) != 0u && iz == 0u)  morphX = 0.0;
            if ((finerMask & 8u) != 0u && iz == nz)  morphX = 0.0;

            float fx = (float)ix - (float)(ix & 1u) * morphX;
            float fz = (float)iz - (float)(iz & 1u) * morphZ;
            gridUv   = float2(fx * invNx, fz * invNz);
        } else if (stitchMask != 0u) {
            if ((stitchMask & 1u) != 0u && ix == 0u)
                iz &= ~1u;
            if ((stitchMask & 2u) != 0u && ix == nx)
                iz &= ~1u;
            if ((stitchMask & 4u) != 0u && iz == 0u)
                ix &= ~1u;
            if ((stitchMask & 8u) != 0u && iz == nz)
                ix &= ~1u;
            gridUv = float2((float)ix * invNx, (float)iz * invNz);
        }
        localPos    = float3(patchOriginAndScale.x + gridUv.x * patchOriginAndScale.w,
                             patchOriginAndScale.y,
                             patchOriginAndScale.z + gridUv.y * patchMeta.x);
        localNormal = float3(0.0, 1.0, 0.0);
        meshUv      = gridUv;
#if WATER_DEBUG_VIEW
        if ((((uint)(gWaterDepthParams.cascadeParams.w + 0.5)) >> 1u) == 6u)
            meshUv = baseUv;
#endif
    }

    bool  hasCustom     = gWaterDepthParams.bodyMeta.y > 0.5;
    float waterfallDrop = max(0.0, gWaterDepthParams.cascadeParams.y);

    if (bodyType == 3u && !hasCustom && waterfallDrop > 0.01) {
        float tDrop = saturate(meshUv.y);
        localPos.y -= waterfallDrop * SafePow(tDrop, 1.35);
        float slopeZ = 1.35 * waterfallDrop * SafePow(max(tDrop, 0.02), 0.35) * 0.12;
        localNormal  = SafeNormalize3(float3(localNormal.x, 1.0, slopeZ), float3(0.0, 1.0, 0.0));
    }

    float3 pos        = mul(gWaterDepthParams.modelMatrix, float4(localPos, 1.0)).xyz;
    float3 baseNormal = mul((float3x3)gWaterDepthParams.normalMatrix, localNormal);
    float  bnLenSq    = dot(baseNormal, baseNormal);
    baseNormal        = bnLenSq > 1e-8 ? baseNormal * rsqrt(bnLenSq) : float3(0.0, 1.0, 0.0);

    float3 disp     = 0.0;
    float3 tangentX = float3(1.0, 0.0, 0.0);
    float3 tangentZ = float3(0.0, 0.0, 1.0);
    float  crestSum = 0.0;

    float camDist      = length(pos - gWaterDepthParams.camera.xyz);
    // Distance attenuation only (continuous across tier boundaries so stitched seams never crack).
    float geoDetailAtt = 1.0 - smoothstep(45.0, 140.0, camDist);

#if WATER_DEBUG_VIEW
    float3 debugVel       = 0.0;
    float  debugEnergy    = 0.0;
    float  wpSignedHeight = 0.0;
#endif

    if (useFft) {
        // Zero-wave-ALU VS path: sample rotated 3-cascade compute FFT displacement textures.
        float3 invL   = gWaterDepthParams.fftCascadeInvLengths.xyz;
        float2 uv0    = pos.xz * invL.x;
        float4 d0     = gFftDisp0.SampleLevel(gFlowSampler, uv0, 0.0);
        float  c1Att  = 1.0 - smoothstep(220.0, 640.0, camDist);
        float  c2Att  = 1.0 - smoothstep(55.0, 185.0, camDist);
        float4 d1     = 0.0;
        if (c1Att > 0.01) {
            d1    = gFftDisp1.SampleLevel(gFlowSampler, Rotate2D(pos.xz, kC1Cos, -kC1Sin) * invL.y, 0.0);
            d1.xz = Rotate2D(d1.xz, kC1Cos, kC1Sin);
        }
        float4 d2     = 0.0;
        if (c2Att > 0.01) {
            d2    = gFftDisp2.SampleLevel(gFlowSampler, Rotate2D(pos.xz, kC2Cos, -kC2Sin) * invL.z, 0.0);
            d2.xz = Rotate2D(d2.xz, kC2Cos, kC2Sin);
        }
        disp += d0.xyz + d1.xyz * c1Att + d2.xyz * c2Att;
        crestSum += d0.w + d1.w * c1Att + d2.w * c2Att;
    } else {
        uint waveCount = min((uint)gWaterDepthParams.surfaceLevel.z, 4u);
        for (uint i = 0; i < waveCount; ++i) {
            EvalGerstnerPrecomputed(pos,
                                    gWaterDepthParams.waveDirections[i],
                                    gWaterDepthParams.waveParams[i],
                                    gWaterDepthParams.waveSteepness[i],
                                    disp,
                                    tangentX,
                                    tangentZ,
                                    crestSum);
#if WATER_DEBUG_VIEW
            {
                float4 dirKp = gWaterDepthParams.waveDirections[i];
                float4 qaWa  = gWaterDepthParams.waveParams[i];
                if (qaWa.y > 1e-5) {
                    float ph = dirKp.z * (dirKp.x * pos.x + dirKp.y * pos.z) + dirKp.w;
                    float sv, cv;
                    sincos(ph, sv, cv);
                    float omega = sqrt(9.81 * max(dirKp.z, 1e-4));
                    debugVel += float3(qaWa.x * omega * dirKp.x * sv, -qaWa.y * omega * cv, qaWa.x * omega * dirKp.y * sv);
                    debugEnergy += 0.5 * 9.81 * qaWa.y * qaWa.y;
                }
            }
#endif
        }

        // Secondary golden-angle wind chop near camera with compile-time constants (0 sqrt/div).
        if (bodyType == 0u && waveCount > 0u && geoDetailAtt > 0.01) {
            float baseAmp = (gWaterDepthParams.waveParams[0].y + gWaterDepthParams.waveParams[1].y) * 0.5;
            float chopAmp = clamp(baseAmp * 0.24, 0.0, 0.075) * geoDetailAtt;
            if (chopAmp > 1e-4) {
                float2 d0      = gWaterDepthParams.waveDirections[0].xy;
                float  d0LenSq = dot(d0, d0);
                d0             = d0LenSq > 1e-6 ? d0 * rsqrt(d0LenSq) : float2(1.0, 0.0);
                static const float2 rotCosSin[4] = {
                    float2(0.77757, 0.62879),
                    float2(0.60582, -0.79560),
                    float2(0.03079, 0.99953),
                    float2(-0.20755, -0.97822),
                };
                static const float ks[4]         = {0.546364, 0.923998, 1.532484, 2.513274};
                static const float omegas[4]     = {2.662619, 3.760638, 5.206366, 7.213019};
                static const float ampScales[4]  = {1.00, 0.68, 0.44, 0.28};
                float dummyCrest = 0.0;
                for (uint sIdx = 0u; sIdx < 4u; ++sIdx) {
                    float2 cs   = rotCosSin[sIdx];
                    float2 sDir = float2(d0.x * cs.x - d0.y * cs.y, d0.x * cs.y + d0.y * cs.x);
                    float  k    = ks[sIdx];
                    float  amp  = chopAmp * ampScales[sIdx];
                    float  wa   = k * amp;
                    float  q    = 0.26 / max(wa * 6.0, 1e-4);
                    EvalGerstnerPrecomputed(pos,
                                            float4(sDir.x, sDir.y, k, (float)sIdx * 1.73 - omegas[sIdx] * t),
                                            float4(q * amp, amp, q * wa, wa),
                                            0.26,
                                            disp,
                                            tangentX,
                                            tangentZ,
                                            dummyCrest);
                }
            }
        }
    }

    uint impulseCount = min((uint)gWaterDepthParams.bodyParams.w, 4u);
    for (uint j = 0; j < impulseCount; ++j) {
        float4 origRad = gWaterDepthParams.impulseOrigins[j];
        float4 ampDir  = gWaterDepthParams.impulseParams[j];
        float2 d       = pos.xz - origRad.xy;
        float  dist    = length(d);
        float  delta   = dist - origRad.w;
        float  rad     = max(origRad.z, 0.05);
        if (abs(delta) <= rad) {
            float arg   = delta / rad * (WATER_PI * 0.5);
            float sArg;
            float cArg;
            sincos(arg, sArg, cArg);
            float pulse = ampDir.x * cArg;
            disp.y += pulse;
            crestSum += abs(pulse) * 0.5;
#if WATER_DEBUG_VIEW
            wpSignedHeight += pulse;
            if (dist > 1e-4) {
                float2 rDir = d / dist;
                debugVel += float3(rDir.x * pulse * 2.0, -ampDir.x * sArg * 2.0, rDir.y * pulse * 2.0);
            }
            debugEnergy += 2.5 * pulse * pulse;
#endif
            if (dist > 1e-4) {
                float slope = -ampDir.x * (WATER_PI * 0.5 / rad) * sArg;
                tangentX.y += slope * (d.x / dist);
                tangentZ.y += slope * (d.y / dist);
            }
        }
    }

    if (gWaterDepthParams.waveletParams.x > 0.0 && geoDetailAtt > 0.01) {
        float att    = exp(-gWaterDepthParams.waveletParams.w * 0.01 * length(pos.xz));
        float phase  = (pos.x * 0.85 + pos.z * 0.52) * 0.7 * gWaterDepthParams.waveletParams.y - gWaterDepthParams.waveletParams.z * t;
        float phase2 = (-pos.x * 0.48 + pos.z * 0.88) * 1.05 * gWaterDepthParams.waveletParams.y - gWaterDepthParams.waveletParams.z * 1.15 * t;
        float a1     = gWaterDepthParams.waveletParams.x * att * geoDetailAtt;
        float s1, c1, s2, c2;
        sincos(phase, s1, c1);
        sincos(phase2, s2, c2);
        disp.y += a1 * (0.65 * s1 + 0.35 * s2);
        float k1 = 0.7 * gWaterDepthParams.waveletParams.y;
        float k2 = 1.05 * gWaterDepthParams.waveletParams.y;
        tangentX.y += a1 * (0.65 * 0.85 * k1 * c1 - 0.35 * 0.48 * k2 * c2);
        tangentZ.y += a1 * (0.65 * 0.52 * k1 * c1 + 0.35 * 0.88 * k2 * c2);
    }

    float breakThreshold = gWaterDepthParams.whirlpoolMotionAndBreaking.z;
    float breakRoll      = gWaterDepthParams.lakeRippleOrWaterfall.z;
    if (breakRoll > 0.0 && crestSum > breakThreshold) {
        float excess = crestSum - breakThreshold;
        disp.x += breakRoll * excess;
        crestSum += excess * gWaterDepthParams.whirlpoolMotionAndBreaking.w;
    }

    float wpOuter = gWaterDepthParams.whirlpoolParams.z;
    float wpCore  = gWaterDepthParams.whirlpoolParams.w;
    if (wpOuter > wpCore) {
        float2 deltaXZ = pos.xz - gWaterDepthParams.whirlpoolParams.xy;
        float  dist    = length(deltaXZ);
        if (dist < wpOuter) {
            float u    = 1.0 - saturate((dist - wpCore) / max(wpOuter - wpCore, 0.01));
            float pull = u * u;
            float draw = gWaterDepthParams.whirlpoolMotionAndBreaking.y;
            disp.y -= draw * pull;
            crestSum += pull * 0.55;
#if WATER_DEBUG_VIEW
            if (dist > 1e-4) {
                float2 tang = float2(-deltaXZ.y / dist, deltaXZ.x / dist);
                float  spin = gWaterDepthParams.whirlpoolMotionAndBreaking.x * pull;
                debugVel.xz += tang * spin;
                debugEnergy += 0.5 * spin * spin;
            }
#endif
            if (dist > 1e-4) {
                float dPull = 2.0 * u / max(wpOuter - wpCore, 0.01);
                float slope = draw * dPull;
                tangentX.y += slope * (deltaXZ.x / dist);
                tangentZ.y += slope * (deltaXZ.y / dist);
            }
        }
    }

    if (bodyType == 0u) {
        WhirlpoolEvalResult wpSum = EvalWhirlpoolFunnelSum(pos.xz, t);
        if (wpSum.insideOuter) {
            disp *= wpSum.fftAttenuation;
            disp.y += wpSum.heightOffset;
            tangentX.y += wpSum.slopeXZ.x;
            tangentZ.y += wpSum.slopeXZ.y;
            crestSum = max(crestSum, wpSum.foam);
        }
    }

    if (bodyType == 2u && gWaterDepthParams.proceduralMisc.w > 0.0) {
        float windMag   = length(gWaterDepthParams.windAndTime.xz);
        float damp      = gWaterDepthParams.lakeRippleOrWaterfall.y;
        float scale     = gWaterDepthParams.lakeRippleOrWaterfall.x;
        float rippleAmp = gWaterDepthParams.proceduralMisc.w * clamp(windMag * 0.1 + 0.25, 0.0, 2.0) / (1.0 + damp * 0.1);
        float p1 = (pos.x * 0.86 + pos.z * 0.51) * scale - t * 1.85;
        float p2 = (-pos.x * 0.42 + pos.z * 0.91) * (scale * 1.37) - t * 2.35;
        float p3 = (pos.x * 0.21 - pos.z * 0.98) * (scale * 1.92) + t * 1.45;
        float c1 = cos(p1), c2 = cos(p2), c3 = cos(p3);
        float dy = rippleAmp * (0.50 * sin(p1) + 0.32 * sin(p2) + 0.18 * sin(p3));
        disp.y += dy;
        tangentX.y += rippleAmp * scale * (0.50 * 0.86 * c1 - 0.32 * 1.37 * 0.42 * c2 + 0.18 * 1.92 * 0.21 * c3);
        tangentZ.y += rippleAmp * scale * (0.50 * 0.51 * c1 + 0.32 * 1.37 * 0.91 * c2 - 0.18 * 1.92 * 0.98 * c3);
#if WATER_DEBUG_VIEW
        float2 lakeDrift = gWaterDepthParams.windAndTime.xz * 0.12 + float2(0.18, 0.11);
        float  vy        = rippleAmp * (0.50 * -1.85 * c1 + 0.32 * -2.35 * c2 + 0.18 * 1.45 * c3);
        float3 lakeVel   = float3(lakeDrift.x, vy, lakeDrift.y);
        debugVel += lakeVel;
        debugEnergy += 0.5 * 9.81 * dy * dy + 0.5 * dot(lakeVel, lakeVel);
#endif
    }

    float3 worldPos   = pos + disp;
    float3 waveNormal = SafeNormalize3(cross(tangentZ, tangentX), float3(0.0, 1.0, 0.0));
    if (waveNormal.y < 0.0 && bodyType != 3u)
        waveNormal = -waveNormal;
    float3 normal = SafeNormalize3(baseNormal + float3(waveNormal.x, waveNormal.y - 1.0, waveNormal.z), float3(0.0, 1.0, 0.0));
    if (normal.y < 0.0 && bodyType != 3u)
        normal = -normal;

    VSOut result;
    result.position  = mul(gWaterDepthParams.viewProjection, float4(worldPos, 1.0));
    result.worldPos  = worldPos;
    result.normal    = normal;
    result.extraFoam = crestSum;
    result.uv        = meshUv;
    result.fftCoord  = pos.xz;
#if WATER_DEBUG_VIEW
    result.debugPatchMeta    = patchMeta.w > 0.5
                                   ? float4(max(patchOriginAndScale.w, patchMeta.x), patchMeta.y, patchMeta.z, 1.0)
                                   : float4(max(gWaterDepthParams.bodyMeta.w, 1.0), 0.0, max(gWaterDepthParams.bodyMeta.z, 4.0), 0.0);
    result.debugWaveDisp     = float4(disp, wpSignedHeight);
    result.debugVelAndEnergy = float4(debugVel, debugEnergy);
#endif
    return result;
}

#if WATER_DEBUG_VIEW
float3 DebugInfernoHeatmap(float t)
{
    float x = saturate(t);
    if (x < 0.25)
        return lerp(float3(0.03, 0.02, 0.10), float3(0.29, 0.05, 0.43), x * 4.0);
    if (x < 0.50)
        return lerp(float3(0.29, 0.05, 0.43), float3(0.73, 0.15, 0.29), (x - 0.25) * 4.0);
    if (x < 0.75)
        return lerp(float3(0.73, 0.15, 0.29), float3(0.96, 0.48, 0.11), (x - 0.50) * 4.0);
    return lerp(float3(0.96, 0.48, 0.11), float3(1.00, 0.96, 0.65), (x - 0.75) * 4.0);
}

float3 DebugSpatialLodColor(float log2Span)
{
    float t = saturate((log2Span - 1.0) / 8.0);
    if (t < 0.25)
        return lerp(float3(0.08, 0.78, 0.36), float3(0.12, 0.74, 0.88), t * 4.0);
    if (t < 0.50)
        return lerp(float3(0.12, 0.74, 0.88), float3(0.95, 0.82, 0.15), (t - 0.25) * 4.0);
    if (t < 0.75)
        return lerp(float3(0.95, 0.82, 0.15), float3(0.95, 0.44, 0.10), (t - 0.50) * 4.0);
    return lerp(float3(0.95, 0.44, 0.10), float3(0.90, 0.12, 0.22), (t - 0.75) * 4.0);
}
#endif

float3 UnprojectSceneWorld(float2 pixelPos, float depth)
{
    float2 clip  = (pixelPos * gWaterDepthParams.display.xy * 2.0 - 1.0) * float2(1.0, gWaterDepthParams.display.z);
    float4 world = mul(gWaterDepthParams.inverseViewProjection, float4(clip, depth, 1.0));
    return abs(world.w) > 1e-6 ? (world.xyz / world.w) : float3(0.0, 0.0, 0.0);
}

FSOut FSMain(VSOut input, bool isFrontFace : SV_IsFrontFace)
{
    uint  drawKind = (uint)(gWaterDepthParams.anomalyMeta.x + 0.5);
    uint  bodyType = (uint)(gWaterDepthParams.cascadeParams.x + 0.5);
    uint  packedDebugAndFlow = (uint)(gWaterDepthParams.cascadeParams.w + 0.5);

    // Precompute quad gradients before any non-uniform discard or divergent branch.
    float2 uvDx       = ddx(input.uv);
    float2 uvDy       = ddy(input.uv);
    float2 uvFw0      = max(abs(uvDx) + abs(uvDy), 1e-4);
    float3 worldPosDx = ddx(input.worldPos);
    float3 worldPosDy = ddy(input.worldPos);
    float3 worldPosFw = max(abs(worldPosDx) + abs(worldPosDy), 1e-4);
    float2 fftDx      = ddx(input.fftCoord);
    float2 fftDy      = ddy(input.fftCoord);
    float2 fftFw      = max(abs(fftDx) + abs(fftDy), 1e-4);
#if WATER_DEBUG_VIEW
    uint   debugMode = packedDebugAndFlow >> 1u;
    float2 wireUv    = input.uv;
    if (drawKind == 1u)
        wireUv.x = SafePow(max(input.uv.x, 0.0), 1.0 / 1.65);
    float2 wireUvFw = max(fwidth(wireUv), 1e-4);
#endif

    // Base ocean discards pixels strictly inside any active POLAR_FUNNEL or drawn PLUNGING_RIBBON OBB hole.
    bool shouldDiscard = false;
    if (drawKind == 0u && bodyType == 0u) {
        uint wpCount = min((uint)(gWaterDepthParams.anomalyMeta.z + 0.5), 4u);
        for (uint wi = 0u; wi < wpCount; ++wi) {
            float4 wpExtra = gWaterDepthParams.whirlpoolFoamAndSeed[wi];
            uint   wpFlags = (uint)(wpExtra.w + 0.5);
            if ((wpFlags & 3u) != 3u)
                continue;
            float2 dXZ   = input.fftCoord - gWaterDepthParams.whirlpoolGeom[wi].xy;
            float  seamR = gWaterDepthParams.whirlpoolSeamAndSpeed[wi].x;
            if (dot(dXZ, dXZ) < seamR * seamR)
                shouldDiscard = true;
        }
        uint bwCount = min((uint)(gWaterDepthParams.anomalyMeta.w + 0.5), 8u);
        for (uint bi = 0u; bi < bwCount; ++bi) {
            float4 bwTiming = gWaterDepthParams.breakingTiming[bi];
            uint   bwFlags  = (uint)(bwTiming.w + 0.5);
            if ((bwFlags & 4u) == 0u)
                continue;
            float4 bwPosDir = gWaterDepthParams.breakingPosAndDir[bi];
            float4 bwShape  = gWaterDepthParams.breakingShape[bi];
            float  dLenSq   = dot(bwPosDir.zw, bwPosDir.zw);
            float2 dir      = dLenSq > 1e-8 ? bwPosDir.zw * rsqrt(dLenSq) : float2(1.0, 0.0);
            float2 right    = float2(-dir.y, dir.x);
            float2 rel      = input.fftCoord - bwPosDir.xy;
            float  halfL    = max(bwShape.x * 0.5, 0.1);
            float  halfW    = max(bwShape.y * 0.5, 0.5);
            if (abs(dot(rel, right)) < halfL && abs(dot(rel, dir)) < halfW)
                shouldDiscard = true;
        }
    }

    float2 screenUv     = input.position.xy * gWaterDepthParams.display.xy;
    float  sceneDepth   = gSceneDepth.SampleLevel(gDepthSampler, screenUv, 0);
    bool   reverseDepth = gWaterDepthParams.depthPolicy.x > 0.5;
    bool   background   = reverseDepth ? sceneDepth <= 0.0 : sceneDepth >= 1.0;

    if (!background) {
        bool occluded = reverseDepth ? (input.position.z < sceneDepth) : (input.position.z > sceneDepth);
        if (occluded)
            shouldDiscard = true;
    }

#if WATER_DEBUG_VIEW
    // Modes 9 and 10 evaluate per-pixel fwidth on computed scalars, so defer discard until after fwidth.
    if (shouldDiscard && debugMode != 9u && debugMode != 10u)
        discard;
#else
    if (shouldDiscard)
        discard;
#endif

    FSOut output;
    output.clipDepth = input.position.z;

#if WATER_DEBUG_VIEW
    if (debugMode == 5u) {
        uint  bType    = (uint)(gWaterDepthParams.cascadeParams.x + 0.5);
        float2 uvFw    = uvFw0;
        float  pDist   = min(min(input.uv.x / uvFw.x, (1.0 - input.uv.x) / uvFw.x),
                             min(input.uv.y / uvFw.y, (1.0 - input.uv.y) / uvFw.y));
        float  border  = 1.0 - smoothstep(0.0, 1.6, pDist);
        if (bType == 0u) {
            float log2Span = log2(max(input.debugPatchMeta.x * 2.0, 2.0));
            output.surfaceData = float4(log2Span, border, 0.0, 2.0);
        } else {
            float du       = max(length(uvFw), 1e-4);
            float dw3      = length(worldPosFw);
            float span3d   = clamp(dw3 / du, 0.25, 512.0);
            float stripe   = frac((input.uv.x + input.uv.y) * 4.0) < 0.5 ? 0.0 : 0.32;
            output.surfaceData = float4(log2(span3d), max(border, stripe * 0.5), 0.0, 2.0);
        }
        output.bodyAux = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
#endif

    float camDist   = length(input.worldPos - gWaterDepthParams.camera.xyz);
    float thickness = max(0.0, gWaterDepthParams.surfaceLevel.x - gWaterDepthParams.surfaceLevel.y);
    if (!background) {
        if (gWaterDepthParams.depthPolicy.z > 0.5) {
            float projA = gWaterDepthParams.depthPolicy.y;
            float denom = sceneDepth - projA;
            float ratio = (abs(denom) > 1e-7) ? ((input.position.z - projA) / denom) : 1.0;
            thickness   = camDist * max(0.0, ratio - 1.0);
        } else {
            float3 sceneWorld = UnprojectSceneWorld(input.position.xy, sceneDepth);
            thickness         = max(0.0, length(sceneWorld - input.worldPos));
        }
    }

    float  waterfallDrop  = gWaterDepthParams.cascadeParams.y;
    float  waterfallSpeed = gWaterDepthParams.cascadeParams.z;
    float hasFlowMap     = (packedDebugAndFlow & 1u) != 0u ? 1.0 : 0.0;
    float t              = gWaterDepthParams.windAndTime.w;

    float2 baseFlow        = gWaterDepthParams.flowParams.xy;
    float  flowMapStrength = gWaterDepthParams.flowParams.z;
    float  flowUvScale     = max(gWaterDepthParams.flowParams.w, 0.001);
    float2 flow            = baseFlow;
    if (bodyType == 3u)
        flow += float2(0.0, waterfallSpeed);

    float swirlScale = gWaterDepthParams.proceduralMisc.z;
    if (bodyType == 0u && swirlScale > 0.0) {
        float swirl = sin(input.worldPos.x * 0.05 - input.worldPos.z * 0.05) * swirlScale;
        flow += float2(-baseFlow.y * swirl, baseFlow.x * swirl);
    }

    float3 n             = SafeNormalize3(input.normal, float3(0.0, 1.0, 0.0));
    bool   frontFacing   = (gWaterDepthParams.display.z >= 0.0) ? isFrontFace : !isFrontFace;
    if (drawKind == 2u && !frontFacing)
        n = -n;
    float  flowTurbBoost = 0.0;
    if (hasFlowMap >= 0.5 && flowMapStrength > 0.0) {
        float2 flowUv     = input.uv * flowUvScale;
        float2 flowUvDx   = uvDx * flowUvScale;
        float2 flowUvDy   = uvDy * flowUvScale;
        float  phase0     = frac(t * 0.25);
        float  phase1     = frac(t * 0.25 + 0.5);
        float  blend      = abs(2.0 * phase0 - 1.0);
        float2 staticVec  = (gFlowMap.SampleGrad(gFlowSampler, flowUv, flowUvDx, flowUvDy).xy * 2.0 - 1.0) * flowMapStrength;
        flow += staticVec;
        float4 sampleA    = gFlowMap.SampleGrad(gFlowSampler, flowUv - flow * (phase0 * 0.16), flowUvDx, flowUvDy);
        float4 sampleB    = gFlowMap.SampleGrad(gFlowSampler, flowUv - flow * (phase1 * 0.16), flowUvDx, flowUvDy);
        float4 advected   = lerp(sampleA, sampleB, blend);
        float2 rippleTilt = (advected.xy * 2.0 - 1.0) * flowMapStrength;
        n                 = SafeNormalize3(n + float3(rippleTilt.x * 0.32, 0.0, rippleTilt.y * 0.32), n);
        flowTurbBoost     = saturate(advected.z);
    }

    float flowSpeedMag = length(flow);
#if WATER_DEBUG_VIEW
    if (debugMode == 3u) {
        float2 fVec = (bodyType == 3u) ? float2(flow.x, -max(abs(waterfallSpeed), abs(flow.y))) : flow;
        float  mag  = length(fVec);
        float3 col  = float3(0.05, 0.09, 0.14);
        if (mag > 0.02) {
            float2 dir     = fVec / mag;
            float  spdNorm = 1.0 - exp(-mag * 0.45);
            float3 dirCol  = float3(dir.x * 0.5 + 0.5, bodyType == 3u ? (0.5 - dir.y * 0.45) : 0.35, dir.y * 0.5 + 0.5);
            float  coord   = (bodyType == 3u) ? (input.uv.y * 10.0 - t * max(mag * 0.45, 0.6))
                                              : (dot(input.worldPos.xz, dir) * 1.8 - t * max(mag * 0.9, 0.5));
            float  streak  = 0.62 + 0.38 * sin(coord * 2.0);
            col            = lerp(col, dirCol * streak, 0.25 + 0.75 * spdNorm);
        } else {
            float2 gCoord  = (bodyType == 3u) ? input.uv * 8.0 : input.worldPos.xz * 0.5;
            float2 gFw     = (bodyType == 3u) ? (uvFw0 * 8.0) : (worldPosFw.xz * 0.5);
            float2 gf      = frac(gCoord);
            float  grid    = 1.0 - smoothstep(0.0, 1.2, min(min(gf.x, 1.0 - gf.x) / gFw.x, min(gf.y, 1.0 - gf.y) / gFw.y));
            float2 windDir = SafeNormalize2(gWaterDepthParams.windAndTime.xz, float2(1.0, 0.0));
            col            = float3(0.06, 0.16, 0.24) + float3(windDir.x * 0.12 + 0.12, 0.10, windDir.y * 0.12 + 0.14) * grid;
        }
        output.surfaceData = float4(saturate(col), 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, saturate(flowSpeedMag / 16.0), 1.0);
        return output;
    }
#endif

    float  nearDetailFade = 1.0 - smoothstep(18.0, 75.0, camDist);
    float  midDetailFade  = 1.0 - smoothstep(55.0, 220.0, camDist);
    float  horizonFlatten = 1.0 - smoothstep(90.0, 560.0, camDist);
    float2 windDrift      = gWaterDepthParams.windAndTime.xz * (t * 0.08) + flow * (t * 0.18);
    float  shoreWidth     = max(gWaterDepthParams.bodyParams.y, 0.1);
    float  shoreT         = 1.0 - saturate(thickness / shoreWidth);
    bool   useFft         = (bodyType == 0u) && (gWaterDepthParams.fftCascadeInvLengths.w > 0.5);

#if WATER_DEBUG_VIEW
    if (debugMode == 6u) {
        // Wireframe: screen-space AA quad edges + triangle diagonal matching BuildWaterUnitGrid / anomaly template tiers.
        float3 baseCol = float3(0.055, 0.102, 0.169) + float3(0.04, 0.07, 0.11) * saturate(abs(n.y) * 0.5 + 0.5);
        float2 nGrid;
        if (drawKind == 1u) {
            uint   idx   = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 3u);
            float4 wpG   = gWaterDepthParams.whirlpoolGeom[idx];
            float  ratio = length(gWaterDepthParams.camera.xz - wpG.xy) / max(wpG.z, 0.1);
            nGrid        = (ratio < 2.2) ? float2(64.0, 128.0)
                         : ((ratio < 5.0) ? float2(40.0, 80.0)
                         : ((ratio < 10.0) ? float2(24.0, 48.0) : float2(12.0, 24.0)));
        } else if (drawKind == 2u) {
            uint   idx   = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 7u);
            float4 bwS   = gWaterDepthParams.breakingShape[idx];
            float2 bwC   = gWaterDepthParams.breakingPosAndDir[idx].xy;
            float  scale = max(max(bwS.x * 0.5, 0.1), max(bwS.y * 0.5, 0.5));
            float  ratio = length(gWaterDepthParams.camera.xz - bwC) / max(scale, 0.1);
            nGrid        = (ratio < 2.5) ? float2(144.0, 72.0)
                         : ((ratio < 5.5) ? float2(96.0, 48.0)
                         : ((ratio < 11.0) ? float2(56.0, 28.0) : float2(28.0, 16.0)));
        } else {
            uint nPack   = max((uint)(input.debugPatchMeta.z + 0.5), 2u);
            uint nXu     = max(nPack & 0xFFu, 1u);
            uint nZu     = (nPack >> 8u) > 0u ? (nPack >> 8u) : nXu;
            nGrid        = float2((float)nXu, (float)nZu);
        }
        float2 gc      = wireUv * nGrid;
        float2 fw      = wireUvFw * nGrid;
        float2 gf      = frac(gc);
        float2 qd      = min(gf, 1.0 - gf) / fw;
        float  edgePx  = min(qd.x, qd.y);
        float  diagPx  = abs(gf.x + gf.y - 1.0) / (fw.x + fw.y);
        edgePx         = min(edgePx, diagPx);
        float  wire    = 1.0 - smoothstep(0.0, 1.35, edgePx);
        float2 pDist   = min(wireUv, 1.0 - wireUv) / wireUvFw;
        float  pBorder = 1.0 - smoothstep(0.0, 1.9, min(pDist.x, pDist.y));
        float3 rgb     = lerp(baseCol, float3(0.18, 0.92, 0.95), wire);
        rgb            = lerp(rgb, float3(1.0, 0.82, 0.40), pBorder);
        output.surfaceData = float4(rgb, 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
    if (debugMode == 7u) {
        // Octree / Spatial Cells: true LOD tier tint on Ocean; 3D world-space voxel cell grid on River/Lake/Waterfall.
        float3 rgb;
        float2 uvFw = uvFw0;
        if (bodyType == 0u) {
            float patchSpan = max(input.debugPatchMeta.x * 2.0, 2.0);
            rgb             = DebugSpatialLodColor(log2(patchSpan)) * 0.68;

            float midDist = min(abs(input.uv.x - 0.5) / uvFw.x, abs(input.uv.y - 0.5) / uvFw.y);
            float subGrid = (1.0 - smoothstep(0.0, 1.2, midDist)) * 0.45;
            rgb           = lerp(rgb, float3(0.95, 0.97, 1.0), subGrid);

            float yCoord = input.worldPos.y * 0.5;
            float yFw    = worldPosFw.y * 0.5;
            float yf     = frac(yCoord);
            float ySlice = 1.0 - smoothstep(0.0, 1.35, min(yf, 1.0 - yf) / yFw);
            rgb          = lerp(rgb, float3(0.25, 0.95, 1.0), ySlice * 0.65);

            float minEdge = min(min(input.uv.x / uvFw.x, (1.0 - input.uv.x) / uvFw.x),
                                min(input.uv.y / uvFw.y, (1.0 - input.uv.y) / uvFw.y));
            float outerLn = 1.0 - smoothstep(0.0, 1.8, minEdge);
            rgb           = lerp(rgb, float3(0.98, 0.98, 0.98), outerLn * 0.85);

            uint   packedM = (uint)(input.debugPatchMeta.y + 0.5);
            uint   stitchM = packedM & 0xFu;
            uint   finerM  = (packedM >> 4u) & 0xFu;
            float  stMask  = 0.0;
            if ((stitchM & 1u) != 0u) stMask = max(stMask, 1.0 - smoothstep(0.0, 0.06, input.uv.x));
            if ((stitchM & 2u) != 0u) stMask = max(stMask, 1.0 - smoothstep(0.0, 0.06, 1.0 - input.uv.x));
            if ((stitchM & 4u) != 0u) stMask = max(stMask, 1.0 - smoothstep(0.0, 0.06, input.uv.y));
            if ((stitchM & 8u) != 0u) stMask = max(stMask, 1.0 - smoothstep(0.0, 0.06, 1.0 - input.uv.y));
            rgb = lerp(rgb, float3(1.0, 0.24, 0.94), stMask * 0.90);
            float fnMask = 0.0;
            if ((finerM & 1u) != 0u) fnMask = max(fnMask, 1.0 - smoothstep(0.0, 0.04, input.uv.x));
            if ((finerM & 2u) != 0u) fnMask = max(fnMask, 1.0 - smoothstep(0.0, 0.04, 1.0 - input.uv.x));
            if ((finerM & 4u) != 0u) fnMask = max(fnMask, 1.0 - smoothstep(0.0, 0.04, input.uv.y));
            if ((finerM & 8u) != 0u) fnMask = max(fnMask, 1.0 - smoothstep(0.0, 0.04, 1.0 - input.uv.y));
            rgb = lerp(rgb, float3(1.0, 0.92, 0.0), fnMask * 0.65);
        } else {
            float3 bodyTint = (bodyType == 1u) ? float3(0.14, 0.56, 0.72) :
                              (bodyType == 2u) ? float3(0.18, 0.68, 0.44) :
                                                 float3(0.62, 0.34, 0.78);
            float3 cell2m   = input.worldPos * 0.5;
            float3 c2Fw     = worldPosFw * 0.5;
            float3 c2f      = frac(cell2m);
            float3 c2d      = min(c2f, 1.0 - c2f) / c2Fw;
            float  grid2m   = 1.0 - smoothstep(0.0, 1.35, min(c2d.x, min(c2d.y, c2d.z)));

            float3 cell05m  = input.worldPos * 2.0;
            float3 c05Fw    = worldPosFw * 2.0;
            float3 c05f     = frac(cell05m);
            float3 c05d     = min(c05f, 1.0 - c05f) / c05Fw;
            float  grid05m  = 1.0 - smoothstep(0.0, 1.1, min(c05d.x, min(c05d.y, c05d.z)));

            float  minEdge  = min(min(input.uv.x / uvFw.x, (1.0 - input.uv.x) / uvFw.x),
                                  min(input.uv.y / uvFw.y, (1.0 - input.uv.y) / uvFw.y));
            float  outerLn  = 1.0 - smoothstep(0.0, 1.9, minEdge);
            rgb             = bodyTint * 0.65;
            rgb             = lerp(rgb, float3(0.30, 0.90, 1.0), grid05m * 0.32);
            rgb             = lerp(rgb, float3(0.98, 0.98, 1.0), grid2m * 0.80);
            rgb             = lerp(rgb, float3(1.0, 0.84, 0.25), outerLn * 0.90);
        }

        output.surfaceData = float4(rgb, 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
    if (debugMode == 8u) {
        // Wave Velocity: body-specific velocity vector (Waterfall uses -Y, Lake uses ripple vel, Ocean uses FFT slope).
        float3 vel = (bodyType == 3u)
                         ? (float3(baseFlow.x, -max(waterfallSpeed, 0.5), baseFlow.y) + input.debugVelAndEnergy.xyz)
                         : (float3(flow.x, 0.0, flow.y) + input.debugVelAndEnergy.xyz);
        if (useFft) {
            float3 invL    = gWaterDepthParams.fftCascadeInvLengths.xyz;
            float  c1FsAtt = 1.0 - smoothstep(220.0, 640.0, camDist);
            float  c2FsAtt = 1.0 - smoothstep(55.0, 185.0, camDist);
            float2 d1Dx    = Rotate2D(fftDx, kC1Cos, -kC1Sin) * invL.y;
            float2 d1Dy    = Rotate2D(fftDy, kC1Cos, -kC1Sin) * invL.y;
            float2 d2Dx    = Rotate2D(fftDx, kC2Cos, -kC2Sin) * invL.z;
            float2 d2Dy    = Rotate2D(fftDy, kC2Cos, -kC2Sin) * invL.z;
            float2 s0      = gFftDeriv0.SampleGrad(gFlowSampler, input.fftCoord * invL.x, fftDx * invL.x, fftDy * invL.x).xy;
            float2 s1      = Rotate2D(gFftDeriv1.SampleGrad(gFlowSampler, Rotate2D(input.fftCoord, kC1Cos, -kC1Sin) * invL.y, d1Dx, d1Dy).xy, kC1Cos, kC1Sin) * c1FsAtt;
            float2 s2      = Rotate2D(gFftDeriv2.SampleGrad(gFlowSampler, Rotate2D(input.fftCoord, kC2Cos, -kC2Sin) * invL.z, d2Dx, d2Dy).xy, kC2Cos, kC2Sin) * c2FsAtt;
            float2 slope   = s0 + s1 + s2;
            vel.xz += slope * 3.132 + gWaterDepthParams.windAndTime.xz * 0.25;
            vel.y  += length(slope) * 1.4;
        }
        float  spd     = length(vel);
        float3 dirCol  = spd > 1e-4 ? (vel / spd) * 0.5 + 0.5 : float3(0.08, 0.12, 0.18);
        float  spdNorm = saturate(spd / (bodyType == 3u ? 8.0 : 3.5));
        float  stripe;
        if (bodyType == 3u) {
            stripe = 0.68 + 0.32 * sin(input.uv.y * 14.0 - t * max(spd, 1.5) * 1.8);
        } else {
            float2 dXZ = SafeNormalize2(vel.xz, float2(1.0, 0.0));
            stripe     = 0.72 + 0.28 * sin(dot(input.worldPos.xz, dXZ) * 2.2 - t * max(spd, 0.4) * 3.0);
        }
        float3 rgb     = lerp(float3(0.04, 0.06, 0.10), dirCol * stripe, 0.18 + 0.82 * spdNorm);
        output.surfaceData = float4(rgb, 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
    if (debugMode == 9u) {
        // Wave Energy: potential + kinetic + rapids/plunge turbulence + FFT spectral slope/variance/folding heatmap.
        float3 vel    = (bodyType == 3u)
                            ? (float3(baseFlow.x, -waterfallSpeed, baseFlow.y) + input.debugVelAndEnergy.xyz)
                            : (float3(flow.x, 0.0, flow.y) + input.debugVelAndEnergy.xyz);
        float  dispY  = input.debugWaveDisp.y;
        float  energy = 0.5 * 9.81 * dispY * dispY + 0.5 * dot(vel, vel) + input.debugVelAndEnergy.w;
        if (bodyType == 1u)
            energy += flowTurbBoost * 2.5;
        if (bodyType == 3u)
            energy += 0.5 * waterfallSpeed * waterfallSpeed * (0.25 + 0.75 * saturate(input.uv.y)) + flowTurbBoost * 2.0;
        if (useFft) {
            float3 invL    = gWaterDepthParams.fftCascadeInvLengths.xyz;
            float  c1FsAtt = 1.0 - smoothstep(220.0, 640.0, camDist);
            float  c2FsAtt = 1.0 - smoothstep(55.0, 185.0, camDist);
            float2 d1Dx    = Rotate2D(fftDx, kC1Cos, -kC1Sin) * invL.y;
            float2 d1Dy    = Rotate2D(fftDy, kC1Cos, -kC1Sin) * invL.y;
            float2 d2Dx    = Rotate2D(fftDx, kC2Cos, -kC2Sin) * invL.z;
            float2 d2Dy    = Rotate2D(fftDy, kC2Cos, -kC2Sin) * invL.z;
            float4 f0      = gFftDeriv0.SampleGrad(gFlowSampler, input.fftCoord * invL.x, fftDx * invL.x, fftDy * invL.x);
            float4 f1      = gFftDeriv1.SampleGrad(gFlowSampler, Rotate2D(input.fftCoord, kC1Cos, -kC1Sin) * invL.y, d1Dx, d1Dy);
            float4 f2      = gFftDeriv2.SampleGrad(gFlowSampler, Rotate2D(input.fftCoord, kC2Cos, -kC2Sin) * invL.z, d2Dx, d2Dy);
            float2 s0      = f0.xy;
            float2 s1      = Rotate2D(f1.xy, kC1Cos, kC1Sin) * c1FsAtt;
            float2 s2      = Rotate2D(f2.xy, kC2Cos, kC2Sin) * c2FsAtt;
            float2 slope   = s0 + s1 + s2;
            float  sVar    = max(0.0, f0.w - dot(s0, s0)) +
                             max(0.0, f1.w - dot(s1, s1)) +
                             max(0.0, f2.w - dot(s2, s2));
            float  fold    = saturate(f0.z * 0.80 + f1.z * 0.85 * c1FsAtt + f2.z * 0.35 * c2FsAtt);
            energy += (dot(slope, slope) + sVar) * 4.0 + fold * 6.0;
        }
        float  eNorm   = 1.0 - exp(-energy * (bodyType == 3u ? 0.08 : 0.25));
        float3 rgb     = DebugInfernoHeatmap(eNorm);
        float  cCoord  = eNorm * 10.0;
        float  cFw     = max(fwidth(cCoord), 1e-4);
        if (shouldDiscard)
            discard;
        float  cf      = frac(cCoord);
        float  contour = 1.0 - smoothstep(0.0, 1.15, min(cf, 1.0 - cf) / cFw);
        rgb            = lerp(rgb, float3(1.0, 1.0, 1.0), contour * 0.25);
        output.surfaceData = float4(rgb, 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
    if (debugMode == 10u) {
        if (shouldDiscard)
            discard;
        // Wave Particles: vertical-safe grid on Waterfall + per-pixel impulse rings and origin markers.
        float2 wgCoord = (bodyType == 3u)
                             ? (float2(input.worldPos.x + input.worldPos.z, input.worldPos.y) * 0.2)
                             : (input.fftCoord * 0.1);
        float2 wgFw    = (bodyType == 3u)
                             ? max(float2(worldPosFw.x + worldPosFw.z, worldPosFw.y) * 0.2, 1e-4)
                             : (fftFw * 0.1);
        float2 wgF     = frac(wgCoord);
        float  wgLine  = 1.0 - smoothstep(0.0, 1.2, min(min(wgF.x, 1.0 - wgF.x) / wgFw.x, min(wgF.y, 1.0 - wgF.y) / wgFw.y));
        float3 rgb     = float3(0.04, 0.07, 0.12) + float3(0.06, 0.10, 0.15) * wgLine + float3(0.03, 0.05, 0.08) * saturate(input.debugWaveDisp.y * 0.5 + 0.5);

        uint impulseCount = min((uint)gWaterDepthParams.bodyParams.w, 4u);
        for (uint j = 0u; j < impulseCount; ++j) {
            float4 origRad = gWaterDepthParams.impulseOrigins[j];
            float4 ampDir  = gWaterDepthParams.impulseParams[j];
            float2 relImp  = input.fftCoord - origRad.xy;
            float  dist    = length(relImp);
            float2 rHat    = SafeNormalize2(relImp, float2(1.0, 0.0));
            float  dFw     = max(abs(dot(rHat, fftDx)) + abs(dot(rHat, fftDy)), 0.02);
            float  delta   = dist - origRad.w;
            float  rad     = max(origRad.z, 0.05);
            if (abs(delta) <= rad) {
                float  pulse  = ampDir.x * cos(delta / rad * (WATER_PI * 0.5));
                float3 pColor = pulse >= 0.0 ? float3(0.0, 0.94, 1.0) : float3(1.0, 0.16, 0.62);
                rgb += pColor * saturate(abs(pulse) * 0.95);
            }
            float frontRing = 1.0 - smoothstep(0.0, max(dFw * 1.5, 0.18), abs(delta));
            rgb             = lerp(rgb, float3(1.0, 0.94, 0.72), frontRing * 0.90);
            float envEdge   = 1.0 - smoothstep(0.0, max(dFw * 1.2, 0.12), abs(abs(delta) - rad));
            rgb             = lerp(rgb, float3(0.65, 0.80, 1.0), envEdge * 0.45);
            float originDot = 1.0 - smoothstep(0.0, max(dFw * 2.5, 0.45), dist);
            rgb             = lerp(rgb, float3(0.18, 1.0, 0.40), originDot);
        }
        output.surfaceData = float4(saturate(rgb), 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
    if (debugMode == 11u) {
        // FFT Cascades: R = 389m swell, G = 79m mid (+29 deg), B = 13.7m capillary (-41 deg) + fold/variance.
        float3 rgb;
        if (useFft) {
            float3 invL    = gWaterDepthParams.fftCascadeInvLengths.xyz;
            float  c1FsAtt = 1.0 - smoothstep(220.0, 640.0, camDist);
            float  c2FsAtt = 1.0 - smoothstep(55.0, 185.0, camDist);
            float2 uv1     = Rotate2D(input.fftCoord, kC1Cos, -kC1Sin) * invL.y;
            float2 uv2     = Rotate2D(input.fftCoord, kC2Cos, -kC2Sin) * invL.z;
            float2 d1Dx    = Rotate2D(fftDx, kC1Cos, -kC1Sin) * invL.y;
            float2 d1Dy    = Rotate2D(fftDy, kC1Cos, -kC1Sin) * invL.y;
            float2 d2Dx    = Rotate2D(fftDx, kC2Cos, -kC2Sin) * invL.z;
            float2 d2Dy    = Rotate2D(fftDy, kC2Cos, -kC2Sin) * invL.z;
            float4 d0      = gFftDisp0.SampleLevel(gFlowSampler, input.fftCoord * invL.x, 0.0);
            float4 d1      = gFftDisp1.SampleLevel(gFlowSampler, uv1, 0.0);
            float4 d2      = gFftDisp2.SampleLevel(gFlowSampler, uv2, 0.0);
            float4 f0      = gFftDeriv0.SampleGrad(gFlowSampler, input.fftCoord * invL.x, fftDx * invL.x, fftDy * invL.x);
            float4 f1      = gFftDeriv1.SampleGrad(gFlowSampler, uv1, d1Dx, d1Dy);
            float4 f2      = gFftDeriv2.SampleGrad(gFlowSampler, uv2, d2Dx, d2Dy);
            float2 s0      = f0.xy;
            float2 s1      = Rotate2D(f1.xy, kC1Cos, kC1Sin) * c1FsAtt;
            float2 s2      = Rotate2D(f2.xy, kC2Cos, kC2Sin) * c2FsAtt;
            float  rBand   = saturate(abs(d0.y) * 1.15 + length(s0) * 0.55);
            float  gBand   = saturate((abs(d1.y) * 2.20 + length(f1.xy) * 0.65) * c1FsAtt);
            float  bBand   = saturate((abs(d2.y) * 4.20 + length(f2.xy) * 0.75) * c2FsAtt);
            float  fold    = saturate(f0.z * 0.80 + f1.z * 0.85 * c1FsAtt + f2.z * 0.35 * c2FsAtt);
            float  sVar    = max(0.0, f0.w - dot(s0, s0)) +
                             max(0.0, f1.w - dot(s1, s1)) +
                             max(0.0, f2.w - dot(s2, s2));
            rgb            = saturate(float3(rBand, gBand, bBand) + float3(0.95, 0.98, 1.0) * saturate(fold * 0.85 + sqrt(sVar) * 0.45));
        } else {
            float2 gc   = (bodyType == 3u)
                              ? (float2(input.worldPos.x + input.worldPos.z, input.worldPos.y) * 0.35)
                              : (input.worldPos.xz * 0.25);
            float2 gFw  = (bodyType == 3u)
                              ? max(float2(worldPosFw.x + worldPosFw.z, worldPosFw.y) * 0.35, 1e-4)
                              : (worldPosFw.xz * 0.25);
            float2 gf   = frac(gc);
            float  grid = 1.0 - smoothstep(0.0, 1.2, min(min(gf.x, 1.0 - gf.x) / gFw.x, min(gf.y, 1.0 - gf.y) / gFw.y));
            float  amp  = saturate(abs(input.debugWaveDisp.y) * 2.2 + flowTurbBoost * 0.6 + saturate(flowSpeedMag * 0.12));
            float  flowSig = saturate(flowSpeedMag * 0.15 + flowTurbBoost * 0.5);
            rgb         = float3(0.06, 0.08, 0.10) + float3(0.95, 0.58, 0.14) * amp + float3(0.10, 0.55, 0.58) * flowSig +
                          float3(0.18, 0.16, 0.10) * grid;
        }
        output.surfaceData = float4(rgb, 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
    if (debugMode == 12u) {
        // Anomaly Patches: distinct colors for base ocean, polar funnel rings/seams, and plunging ribbon curl phases.
        float3 rgb;
        if (drawKind == 1u) {
            float rRatio = saturate(input.uv.x);
            float seamBand = smoothstep(0.88, 0.99, rRatio);
            float ringWave = 0.5 + 0.5 * sin(rRatio * 36.0);
            rgb = lerp(float3(0.75, 0.14, 0.92), float3(0.10, 0.92, 0.95), ringWave * 0.55);
            rgb = lerp(rgb, float3(1.0, 0.92, 0.15), seamBand);
        } else if (drawKind == 2u) {
            uint   idx      = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 7u);
            float4 bwShape  = gWaterDepthParams.breakingShape[idx];
            float  halfL    = max(bwShape.x * 0.5, 0.1);
            float  halfW    = max(bwShape.y * 0.5, 0.5);
            float  overlap  = max(0.30, min(halfL, halfW) * 0.025);
            float  cCoord   = (input.uv.x * 2.0 - 1.0) * (halfL + overlap);
            float  sCoord   = (input.uv.y * 2.0 - 1.0) * (halfW + overlap);
            float  obbDist  = max(abs(cCoord) - halfL, abs(sCoord) - halfW);
            float  seamRing = 1.0 - smoothstep(0.0, 0.55, abs(obbDist));
            float  p        = saturate(input.debugPatchMeta.x);
            float  lip      = saturate(input.debugPatchMeta.y);
            rgb             = lerp(float3(1.0, 0.55, 0.08), float3(1.0, 0.12, 0.18), p);
            rgb             = lerp(rgb, float3(1.0, 0.98, 0.65), lip * 0.65);
            rgb             = lerp(rgb, float3(0.20, 1.0, 0.35), seamRing);
        } else {
            rgb = float3(0.08, 0.24, 0.34);
            uint wpCount = min((uint)(gWaterDepthParams.anomalyMeta.z + 0.5), 4u);
            for (uint wi = 0u; wi < wpCount; ++wi) {
                uint wpFlags = (uint)(gWaterDepthParams.whirlpoolFoamAndSeed[wi].w + 0.5);
                if ((wpFlags & 3u) != 3u)
                    continue;
                float dist  = length(input.fftCoord - gWaterDepthParams.whirlpoolGeom[wi].xy);
                float seamR = gWaterDepthParams.whirlpoolSeamAndSpeed[wi].x;
                float ring  = 1.0 - smoothstep(0.0, 0.75, abs(dist - seamR));
                rgb         = lerp(rgb, float3(1.0, 0.85, 0.12), ring);
            }
            uint bwCount = min((uint)(gWaterDepthParams.anomalyMeta.w + 0.5), 8u);
            for (uint bi = 0u; bi < bwCount; ++bi) {
                uint bwFlags = (uint)(gWaterDepthParams.breakingTiming[bi].w + 0.5);
                if ((bwFlags & 4u) == 0u)
                    continue;
                float4 bwPosDir = gWaterDepthParams.breakingPosAndDir[bi];
                float4 bwShape  = gWaterDepthParams.breakingShape[bi];
                float  dLenSq   = dot(bwPosDir.zw, bwPosDir.zw);
                float2 dir      = dLenSq > 1e-8 ? bwPosDir.zw * rsqrt(dLenSq) : float2(1.0, 0.0);
                float2 right    = float2(-dir.y, dir.x);
                float2 rel      = input.fftCoord - bwPosDir.xy;
                float  halfL    = max(bwShape.x * 0.5, 0.1);
                float  halfW    = max(bwShape.y * 0.5, 0.5);
                float  obbDist  = max(abs(dot(rel, right)) - halfL, abs(dot(rel, dir)) - halfW);
                float  ring     = 1.0 - smoothstep(0.0, 0.65, abs(obbDist));
                rgb             = lerp(rgb, float3(0.20, 1.0, 0.35), ring);
            }
        }
        output.surfaceData = float4(saturate(rgb), 2.0);
        output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, drawKind == 2u), 0.0, 0.0, 1.0);
        return output;
    }
#endif

    float foamLace     = 0.5;
    float foamNoiseVal = 0.5;
    float roughBoost   = 0.0;
    float crestRaw     = 0.0;

    if (useFft) {
        // Multi-cascade spectral FFT derivatives with distance-gated cascade fetches.
        float3 invL       = gWaterDepthParams.fftCascadeInvLengths.xyz;
        float  c1FsAtt    = 1.0 - smoothstep(220.0, 640.0, camDist);
        float  c2FsAtt    = 1.0 - smoothstep(55.0, 185.0, camDist);
        float4 f0         = gFftDeriv0.SampleGrad(gFlowSampler, input.fftCoord * invL.x, fftDx * invL.x, fftDy * invL.x);
        float2 s0         = f0.xy;
        float4 f1         = float4(0.0, 0.0, 0.0, 0.0);
        float2 s1         = float2(0.0, 0.0);
        if (c1FsAtt > 0.01) {
            float2 d1Dx = Rotate2D(fftDx, kC1Cos, -kC1Sin) * invL.y;
            float2 d1Dy = Rotate2D(fftDy, kC1Cos, -kC1Sin) * invL.y;
            f1 = gFftDeriv1.SampleGrad(gFlowSampler, Rotate2D(input.fftCoord, kC1Cos, -kC1Sin) * invL.y, d1Dx, d1Dy);
            s1 = Rotate2D(f1.xy, kC1Cos, kC1Sin) * c1FsAtt;
        }
        float4 f2         = float4(0.0, 0.0, 0.0, 0.0);
        float2 s2         = float2(0.0, 0.0);
        if (c2FsAtt > 0.01) {
            float2 d2Dx = Rotate2D(fftDx, kC2Cos, -kC2Sin) * invL.z;
            float2 d2Dy = Rotate2D(fftDy, kC2Cos, -kC2Sin) * invL.z;
            f2 = gFftDeriv2.SampleGrad(gFlowSampler, Rotate2D(input.fftCoord, kC2Cos, -kC2Sin) * invL.z, d2Dx, d2Dy);
            s2 = Rotate2D(f2.xy, kC2Cos, kC2Sin) * c2FsAtt;
        }
        WhirlpoolEvalResult wpSum = EvalWhirlpoolFunnelSum(input.fftCoord, t);
        float2 totalSlope = (s0 + s1 + s2) * (0.35 + 0.65 * horizonFlatten) * wpSum.fftAttenuation;

        // Crest-elevation-gated breaking energy suppresses foam in wave troughs.
        float waveHeight     = input.worldPos.y - gWaterDepthParams.surfaceLevel.x;
        float crestElevGate  = smoothstep(0.04, 0.48, waveHeight);
        float steepBreaker   = smoothstep(0.38, 0.82, length(s0 + s1)) * 0.45;
        float fftFold        = saturate(f0.z * 0.90 + f1.z * 0.85 * c1FsAtt + f2.z * 0.48 * c2FsAtt + steepBreaker);
        // Strict trough suppression (0.08 floor) keeps troughs clear while elevated swell crests break cleanly.
        float breakingEnergy = fftFold * (0.08 + 0.92 * crestElevGate);

        // Merge micro-capillary ripple and wind-streaked foam into at most 2 gDetailTex fetches.
        float microFade = 1.0 - smoothstep(14.0, 68.0, camDist);
        bool  needFoam  = (breakingEnergy > 0.04 || shoreT > 0.005 || drawKind == 1u);
        if (microFade > 0.005 || needFoam) {
            float2 wRaw      = gWaterDepthParams.windAndTime.xz;
            float  wLen      = length(wRaw);
            float2 windDir   = (wLen > 0.05) ? (wRaw / wLen) : float2(1.0, 0.0);
            float2 windPerp  = float2(-windDir.y, windDir.x);
            float2 windCoord = float2(dot(input.fftCoord, windDir), dot(input.fftCoord, windPerp));

            float2 uvA   = windCoord * float2(0.065, 0.145) + float2(t * 0.025, 0.0);
            float2 uvADx = float2(dot(fftDx, windDir), dot(fftDx, windPerp)) * float2(0.065, 0.145);
            float2 uvADy = float2(dot(fftDy, windDir), dot(fftDy, windPerp)) * float2(0.065, 0.145);
            float2 uvB   = Rotate2D(input.fftCoord, 0.80, 0.60) * 0.32 - windDrift * 0.09;
            float2 uvBDx = Rotate2D(fftDx, 0.80, 0.60) * 0.32;
            float2 uvBDy = Rotate2D(fftDy, 0.80, 0.60) * 0.32;
            float4 dA    = gDetailTex.SampleGrad(gFlowSampler, uvA, uvADx, uvADy);
            float4 dB    = gDetailTex.SampleGrad(gFlowSampler, uvB, uvBDx, uvBDy);

            if (microFade > 0.005) {
                float2 gA = dA.rg * 2.0 - 1.0;
                float2 gB = Rotate2D(dB.rg * 2.0 - 1.0, 0.80, -0.60);
                totalSlope += (gA * (0.14 * microFade) + gB * (0.19 * microFade)) * wpSum.fftAttenuation;
            }
            if (needFoam) {
                foamNoiseVal = dA.b * 0.52 + dB.b * 0.48;
                foamLace     = saturate(dA.b * 0.34 + dB.b * 0.66);
            }
        }

        float3 fftNormal = SafeNormalize3(float3(-totalSlope.x, 1.0, -totalSlope.y), float3(0.0, 1.0, 0.0));
        if (drawKind == 2u) {
            uint   idx        = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 7u);
            float  curlBlend  = EvalBreakingRibbonCurlBlend(idx, input.uv);
            float3 wpN        = SafeNormalize3(float3(-wpSum.slopeXZ.x, 1.0, -wpSum.slopeXZ.y), float3(0.0, 1.0, 0.0));
            float3 baseOceanN = SafeNormalize3(fftNormal + float3(wpN.x, wpN.y - 1.0, wpN.z), float3(0.0, 1.0, 0.0));
            n                 = SafeNormalize3(lerp(baseOceanN, n, curlBlend), n);
        } else {
            n = SafeNormalize3(fftNormal + float3(n.x, n.y - 1.0, n.z), n);
        }
        if (drawKind != 2u && n.y < 0.0)
            n = -n;

        float slopeVar = max(0.0, f0.w - dot(s0, s0)) +
                         max(0.0, f1.w - dot(s1, s1)) +
                         max(0.0, f2.w - dot(s2, s2));
        // Distance-gated LEAN roughness keeps foreground ripples crisp and glossy.
        float leanGate = smoothstep(8.0, 48.0, camDist);
        roughBoost     = saturate(sqrt(slopeVar) * (0.22 + 0.48 * leanGate));

        float farFoamMix = smoothstep(45.0, 160.0, camDist);
        float coreFoam   = smoothstep(0.30, 0.70, breakingEnergy + (foamNoiseVal - 0.45) * 0.20);
        float trailBand  = smoothstep(0.14, 0.44, breakingEnergy) *
                           smoothstep(lerp(0.36, 0.18, farFoamMix), lerp(0.74, 0.52, farFoamMix), foamLace);
        crestRaw         = max(coreFoam * (0.72 + 0.28 * foamNoiseVal), trailBand * 0.74);
    } else {
        float ribbonCurlBlend = 1.0;
        WhirlpoolEvalResult wpSum;
        wpSum.fftAttenuation = 1.0;
        wpSum.slopeXZ        = float2(0.0, 0.0);
        if (bodyType == 0u)
            wpSum = EvalWhirlpoolFunnelSum(input.fftCoord, t);
        if (drawKind == 2u) {
            uint   idx      = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 7u);
            ribbonCurlBlend = EvalBreakingRibbonCurlBlend(idx, input.uv);
            float3 bDisp    = 0.0, bTx = float3(1.0, 0.0, 0.0), bTz = float3(0.0, 0.0, 1.0);
            float  bCrest   = 0.0;
            float3 baseRef  = float3(input.fftCoord.x, gWaterDepthParams.surfaceLevel.x, input.fftCoord.y);
            EvalOceanBaseDisplacement(baseRef, false, bodyType, camDist, t, bDisp, bTx, bTz, bCrest);
            float3 bBaseN     = SafeNormalize3(cross(bTz, bTx), float3(0.0, 1.0, 0.0));
            if (bBaseN.y < 0.0)
                bBaseN = -bBaseN;
            float3 baseOceanN = SafeNormalize3(float3(bBaseN.x * wpSum.fftAttenuation - wpSum.slopeXZ.x,
                                                      max(bBaseN.y, 0.05),
                                                      bBaseN.z * wpSum.fftAttenuation - wpSum.slopeXZ.y),
                                               float3(0.0, 1.0, 0.0));
            n                 = SafeNormalize3(lerp(baseOceanN, n, ribbonCurlBlend), n);
        }
        // Pre-baked 256x256 tileable Voronoi/FBM detail texture (rg=slope, b=lacy foam, a=caustic)
        if (midDetailFade > 0.005) {
            float2 uv0   = input.worldPos.xz * 0.042 + windDrift * 0.075;
            float2 uv0Dx = worldPosDx.xz * 0.042;
            float2 uv0Dy = worldPosDy.xz * 0.042;
            float4 d0    = gDetailTex.SampleGrad(gFlowSampler, uv0, uv0Dx, uv0Dy);
            float2 grad  = (d0.rg * 2.0 - 1.0) * (0.28 * midDetailFade);
            foamNoiseVal = d0.b;
            foamLace     = d0.b;

            if (nearDetailFade > 0.005) {
                float2 rotP  = float2(input.worldPos.x * 0.80 - input.worldPos.z * 0.60,
                                      input.worldPos.x * 0.60 + input.worldPos.z * 0.80);
                float2 uv1   = rotP * 0.135 - windDrift * 0.12 + t * float2(0.021, -0.015);
                float2 uv1Dx = Rotate2D(worldPosDx.xz, 0.80, 0.60) * 0.135;
                float2 uv1Dy = Rotate2D(worldPosDy.xz, 0.80, 0.60) * 0.135;
                float4 d1    = gDetailTex.SampleGrad(gFlowSampler, uv1, uv1Dx, uv1Dy);
                float2 g1    = d1.rg * 2.0 - 1.0;
                grad += float2(g1.x * 0.80 + g1.y * 0.60, -g1.x * 0.60 + g1.y * 0.80) * (0.24 * nearDetailFade);
                foamNoiseVal = d0.b * 0.55 + d1.b * 0.45;
                foamLace     = d0.b * 0.45 + d1.b * 0.55;
            }
            float detailWeight = ((drawKind == 2u) ? (1.0 - ribbonCurlBlend) : 1.0) * wpSum.fftAttenuation;
            n = SafeNormalize3(n + float3(grad.x, 0.0, grad.y) * detailWeight, n);
            if (drawKind != 2u && n.y < 0.0)
                n = -n;
        }
        if (bodyType != 3u) {
            float flattenFactor = (drawKind == 2u) ? lerp(0.18 + 0.82 * horizonFlatten, 1.0, ribbonCurlBlend)
                                                   : (0.18 + 0.82 * horizonFlatten);
            n = SafeNormalize3(lerp(float3(0.0, 1.0, 0.0), n, flattenFactor), float3(0.0, 1.0, 0.0));
        }
        crestRaw = smoothstep(0.58, 1.12, input.extraFoam + (foamNoiseVal - 0.5) * 0.28);
    }

    float mistFactor = 0.0;
    if (bodyType == 3u) {
        float plungeBand = smoothstep(0.58, 0.96, saturate(input.uv.y));
        mistFactor = saturate(gWaterDepthParams.proceduralMisc.w * (0.20 + 0.80 * plungeBand) * (0.65 + 0.35 * foamNoiseVal));
    }

    float foamPattern = smoothstep(0.28, 0.72, foamNoiseVal);
    float lacyFoam    = foamPattern * smoothstep(0.24, 0.74, foamLace);
    float shoreFoam   = 0.0;
    if (shoreT > 0.001 && gWaterDepthParams.bodyParams.z > 0.001) {
        float contactFroth = smoothstep(0.78, 0.98, shoreT) * (0.50 + 0.50 * lacyFoam);
        float swashRipple  = SafePow(saturate(sin(thickness * 4.5 - t * 2.3 + foamNoiseVal * 4.0) * 0.5 + 0.5), 2.5);
        float shoreBody    = max(contactFroth, (shoreT * shoreT) * swashRipple * lacyFoam * 0.85);
        shoreFoam          = saturate(shoreBody) * gWaterDepthParams.bodyParams.z;
    }

    float crestFoam = useFft
                          ? (saturate(crestRaw * gWaterDepthParams.bodyParams.x) * (0.55 + 0.45 * midDetailFade))
                          : (saturate(crestRaw * lacyFoam * gWaterDepthParams.bodyParams.x) * midDetailFade);

    float riverRapids  = (bodyType == 1u)
                             ? saturate((flowTurbBoost - 0.45) * 1.6) * foamPattern * gWaterDepthParams.bodyParams.z * 0.42
                             : 0.0;

    float cascadeFoam = 0.0;
    if (bodyType == 3u) {
        float2 cascadeUv   = float2(input.uv.x * 1.35, input.uv.y * 0.32 - t * max(waterfallSpeed * 0.045, 0.22));
        float2 cascDx      = uvDx * float2(1.35, 0.32);
        float2 cascDy      = uvDy * float2(1.35, 0.32);
        float  streakNoise = gDetailTex.SampleGrad(gFlowSampler, cascadeUv, cascDx, cascDy).b * 0.65 +
                             gDetailTex.SampleGrad(gFlowSampler, cascadeUv * float2(2.3, 1.7) + float2(0.21, -t * 0.24),
                                                   cascDx * float2(2.3, 1.7), cascDy * float2(2.3, 1.7)).b * 0.35;
        float  plungeZone  = smoothstep(0.62, 0.95, saturate(input.uv.y));
        float  streakMask  = smoothstep(0.32, 0.78, streakNoise + plungeZone * 0.42 + flowTurbBoost * 0.25);
        float  speedBoost  = saturate(waterfallSpeed * 0.045 + saturate(waterfallDrop * 0.015));
        cascadeFoam        = saturate(streakMask * (0.45 + 0.55 * speedBoost)) * max(gWaterDepthParams.bodyParams.z, 0.5);
    }

    float totalFoam = saturate(crestFoam + max(shoreFoam, riverRapids) + cascadeFoam);
    bool  isThinWall = (drawKind == 2u);
    if (drawKind == 0u && bodyType == 0u) {
        float trailBase = EvalBreakingWaveFoamTrail(input.fftCoord);
        if (trailBase > 0.001) {
            float tNoise0    = gDetailTex.SampleGrad(gFlowSampler, input.fftCoord * 0.12 + t * float2(0.03, -0.02),
                                                     fftDx * 0.12, fftDy * 0.12).b;
            float tNoise1    = gDetailTex.SampleGrad(gFlowSampler, input.fftCoord * 0.29 - t * float2(0.05, 0.04),
                                                     fftDx * 0.29, fftDy * 0.29).b;
            float trailNoise = tNoise0 * 0.62 + tNoise1 * 0.38;
            totalFoam        = saturate(max(totalFoam, trailBase * smoothstep(0.26, 0.72, trailNoise)));
        }
    } else if (drawKind == 1u) {
        uint   idx         = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 3u);
        float4 wpGeom      = gWaterDepthParams.whirlpoolGeom[idx];
        float4 wpSpd       = gWaterDepthParams.whirlpoolSeamAndSpeed[idx];
        float4 wpSpiral    = gWaterDepthParams.whirlpoolSpiralAndFlags[idx];
        float4 wpExtra     = gWaterDepthParams.whirlpoolFoamAndSeed[idx];
        float2 rel         = input.fftCoord - wpGeom.xy;
        float  dist        = length(rel);
        float  theta       = (dot(rel, rel) > 1e-8) ? atan2(rel.y, rel.x) : 0.0;
        float  logR        = log(max(dist, wpGeom.w * 0.5));
        float  signDir     = wpSpd.y >= 0.0 ? 1.0 : -1.0;
        float  omega       = (1.6 + 0.15 * abs(wpSpd.y)) * signDir;
        float2 logSpiralUv = float2(theta * wpSpiral.x / (2.0 * WATER_PI) + wpSpiral.y * logR * 0.35 - omega * t * 0.15,
                                    logR * 0.65 - t * 0.25);
        float2 warpSample  = gDetailTex.SampleLevel(gFlowSampler, logSpiralUv * 0.55, 0.0).rg - 0.5;
        float2 warpedUv    = logSpiralUv + warpSample * 0.18;
        float4 sSample0    = gDetailTex.SampleLevel(gFlowSampler, warpedUv, 0.0);
        float  sFoam1      = gDetailTex.SampleLevel(gFlowSampler, warpedUv * 2.15 + float2(0.31, -t * 0.18), 0.0).b;
        float  sFilaments  = saturate(sSample0.b * 0.62 + sFoam1 * 0.38);
        float  coreT       = (wpGeom.w < wpSpd.x) ? (1.0 - smoothstep(wpGeom.w, wpSpd.x, dist)) : 0.0;
        float  spPhase     = wpSpiral.x * theta + wpSpiral.y * logR - omega * t + wpExtra.z * 0.73;
        float  spHarmonic  = sin(spPhase) + 0.35 * sin(2.0 * spPhase + 1.1);
        float  spWave      = saturate(0.5 + 0.5 * (spHarmonic / 1.35));
        float  spiralMask  = SafePow(spWave, 2.4) * smoothstep(0.28, 0.74, sFilaments);
        float  rimShear    = smoothstep(0.0, 0.26, coreT) * (1.0 - smoothstep(0.32, 0.62, coreT)) *
                             smoothstep(0.36, 0.78, sFilaments) * 0.55;
        float  spFoam      = saturate((spiralMask * coreT + rimShear) * wpExtra.x * 0.90);
        float2 rHat        = dist > 1e-4 ? (rel / dist) : float2(1.0, 0.0);
        float2 tHat        = float2(-rHat.y, rHat.x);
        float2 sGrad       = (sSample0.rg * 2.0 - 1.0) * (0.20 * (0.25 + 0.75 * coreT));
        n                  = SafeNormalize3(n + float3(tHat.x * sGrad.x + rHat.x * sGrad.y, 0.0,
                                                       tHat.y * sGrad.x + rHat.y * sGrad.y), n);
        totalFoam          = saturate(max(totalFoam, spFoam));
        mistFactor         = max(mistFactor, saturate(SafePow(coreT, 3.0) * wpExtra.y * 0.22));
        thickness          = max(thickness, 8.0 + coreT * 36.0);
    } else if (drawKind == 2u) {
        uint   idx        = min((uint)(gWaterDepthParams.anomalyMeta.y + 0.5), 7u);
        float4 bwShape    = gWaterDepthParams.breakingShape[idx];
        float  halfL      = max(bwShape.x * 0.5, 0.1);
        float  halfW      = max(bwShape.y * 0.5, 0.5);
        float  overlap    = max(0.30, min(halfL, halfW) * 0.025);
        float  cCoord     = (input.uv.x * 2.0 - 1.0) * (halfL + overlap);
        float  sCoord     = (input.uv.y * 2.0 - 1.0) * (halfW + overlap);
        float  envC       = 1.0 - smoothstep(0.68, 0.96, abs(cCoord) / halfL);
        float  envS       = 1.0 - smoothstep(0.84, 1.0, abs(sCoord) / (0.94 * halfW));
        float  edgeEnv    = envC * envS;

        float  pWave      = saturate(gWaterDepthParams.breakingTiming[idx].x);
        float  pLocal     = saturate(pWave + (input.uv.x - 0.5) * 0.32);
        float  curlPhase  = smoothstep(0.22, 0.62, pLocal) * (1.0 - smoothstep(0.86, 1.0, pLocal));

        float2 ribUv0     = float2(input.uv.x * 5.0, input.uv.y * 1.1 - t * 0.55);
        float2 ribUv1     = float2(input.uv.x * 11.5 + 0.37, input.uv.y * 2.1 - t * 0.95);
        float4 rib0       = gDetailTex.SampleGrad(gFlowSampler, ribUv0, uvDx * float2(5.0, 1.1), uvDy * float2(5.0, 1.1));
        float4 rib1       = gDetailTex.SampleGrad(gFlowSampler, ribUv1, uvDx * float2(11.5, 2.1), uvDy * float2(11.5, 2.1));
        float2 ribGrad    = (rib0.rg * 2.0 - 1.0) * 0.14 + (rib1.rg * 2.0 - 1.0) * 0.06;
        float3 refUp      = abs(n.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
        float3 tangX      = SafeNormalize3(cross(refUp, n), float3(1.0, 0.0, 0.0));
        float3 tangY      = cross(n, tangX);
        n                 = SafeNormalize3(n + (tangX * ribGrad.x + tangY * ribGrad.y) * edgeEnv, n);

        float2 turbUv0    = float2(input.uv.x * 4.2, input.uv.y * 3.0 - t * 0.45) + (rib0.rg - 0.5) * 0.18;
        float2 turbUv1    = float2(input.uv.x * 10.5 + 0.19, input.uv.y * 8.2 - t * 0.85);
        float  fbm0       = gDetailTex.SampleLevel(gFlowSampler, turbUv0, 0.0).b;
        float  fbm1       = gDetailTex.SampleLevel(gFlowSampler, turbUv1, 0.0).b;
        float  tornNoise  = fbm0 * 0.60 + fbm1 * 0.40;
        // Two crisp aerated zones (lip tip [0.40..0.54] and plunging trough boil [0.76..0.90]), keeping concave inner face glossy.
        float  lipBand    = smoothstep(0.40, 0.45, input.uv.y) * (1.0 - smoothstep(0.50, 0.54, input.uv.y)) * envC;
        float  toeBand    = smoothstep(0.76, 0.81, input.uv.y) * (1.0 - smoothstep(0.86, 0.90, input.uv.y)) * envC;
        float  foamInt    = max(gWaterDepthParams.breakingFoamAndSpray[idx].x, 0.0);
        float  lipFoam    = max(input.extraFoam, lipBand * curlPhase * foamInt) * edgeEnv * smoothstep(0.24, 0.68, tornNoise);
        float  toeFoam    = (toeBand * 0.85 * curlPhase * foamInt) * edgeEnv * smoothstep(0.32, 0.74, tornNoise);
        totalFoam         = saturate(max(totalFoam, max(lipFoam, toeFoam)));

        // Restrict thin-wall translucency strictly to the upper overhanging curling lip [0.30..0.58].
        float  lipThinMask = smoothstep(0.30, 0.38, input.uv.y) * (1.0 - smoothstep(0.50, 0.58, input.uv.y)) * envC * curlPhase;
        isThinWall         = lipThinMask > 0.08;
        if (isThinWall) {
            float thinBlend = smoothstep(0.08, 0.55, lipThinMask);
            thickness       = lerp(thickness, max(gWaterDepthParams.breakingTiming[idx].y, 0.05), thinBlend);
        }
        mistFactor         = max(mistFactor, saturate((lipBand + toeBand * 0.75) * curlPhase * 0.18));
    }

    float  hasSeabed = (!background && thickness < 36.0) ? 1.0 : 0.0;
    float2 octN      = OctEncodeNormal(n);

    output.surfaceData = float4(thickness, totalFoam, octN.x, octN.y + 2.0);
    output.bodyAux     = float4(PackBodyAuxR(gWaterDepthParams.bodyMeta.x, isThinWall), saturate(mistFactor), roughBoost, hasSeabed);
    return output;
}
