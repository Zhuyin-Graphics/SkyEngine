// Created on 2026/12/17.
#ifndef WATER_DEBUG_VIEW
#define WATER_DEBUG_VIEW 0
#endif
#include <aurora/TileLocalRead.slangh>
#include <water/WaterSurfacePass.slangh>
#include "WaterOceanCommon.slangh"

// Dual-mode pixel-local water G-buffer inputs (SubpassInput on Apple Silicon/Vulkan TBDR, Texture2D elsewhere).
[AuroraResource(1, 2, "water/WaterSurfacePass.h")] [[vk::binding(2, 1)]] AURORA_TILE_INPUT_ATTR(2) AURORA_TILE_INPUT_TYPE(float4) gWaterClipDepth;
[AuroraResource(1, 3, "water/WaterSurfacePass.h")] [[vk::binding(3, 1)]] AURORA_TILE_INPUT_ATTR(0) AURORA_TILE_INPUT_TYPE(float4) gWaterSurfaceData;
[AuroraResource(1, 4, "water/WaterSurfacePass.h")] [[vk::binding(4, 1)]] AURORA_TILE_INPUT_ATTR(1) AURORA_TILE_INPUT_TYPE(float4) gWaterBodyAux;

static const float WATER_SURFACE_UNUSED_GUARD = 0.0;

struct VSOut {
    float4 position : SV_Position;
    float3 rayDir   : TEXCOORD0;
};

struct SurfaceOut {
    AURORA_TILE_OUTPUT_ATTR(3, 0) float4 color : AURORA_TILE_OUTPUT_SEM(SV_Target3, SV_Target0);
};

struct ReactiveOut {
    AURORA_TILE_OUTPUT_ATTR(4, 0) float4 reactive : AURORA_TILE_OUTPUT_SEM(SV_Target4, SV_Target0);
};

VSOut VSMain(uint id : SV_VertexID)
{
    float2 p    = float2((id << 1) & 2, id & 2);
    float2 clip = p * 2.0 - 1.0;

    VSOut result;
    result.position = float4(clip, 0.0, 1.0);
    result.rayDir   = 0.0;

    if (gWaterSurface.depthPolicy.z > 0.5) {
        static const float kRefDepth = 0.5;
        float4 worldPt4 = mul(gWaterSurface.inverseViewProjection, float4(clip.x, clip.y, kRefDepth, 1.0));
        float3 worldPt  = abs(worldPt4.w) > 1e-6 ? (worldPt4.xyz / worldPt4.w) : gWaterSurface.camera.xyz;
        float  projA    = gWaterSurface.depthPolicy.y;
        float  projB    = gWaterSurface.depthPolicy.w;
        float  denom    = kRefDepth - projA;
        float  refViewZ = abs(denom) > 1e-6 ? (projB / denom) : 1.0;
        result.rayDir   = abs(refViewZ) > 1e-6 ? ((worldPt - gWaterSurface.camera.xyz) / refViewZ) : float3(0.0, 0.0, 1.0);
    }
    return result;
}

float3 UnprojectWaterWorld(float2 pixelPos, float depth)
{
    float2 clip  = (pixelPos * gWaterSurface.display.xy * 2.0 - 1.0) * float2(1.0, gWaterSurface.display.z);
    float4 world = mul(gWaterSurface.inverseViewProjection, float4(clip, depth, 1.0));
    return abs(world.w) > 1e-6 ? (world.xyz / world.w) : gWaterSurface.camera.xyz;
}

bool IsBackgroundDepth(float d, bool reverseDepth)
{
    return reverseDepth ? d <= 0.0 : d >= 1.0;
}

float DistributionGgx(float ndoth, float roughness)
{
    float a  = roughness * roughness;
    float a2 = a * a;
    float d  = ndoth * ndoth * (a2 - 1.0) + 1.0;
    return a2 / max(WATER_PI * d * d, 1e-5);
}

#if WATER_DEBUG_VIEW
float3 QuadtreeLodColor(float log2Span)
{
    float t = saturate((log2Span - 1.0) / 8.0);
    if (t < 0.25)
        return lerp(float3(0.10, 0.85, 0.35), float3(0.15, 0.80, 0.90), t * 4.0);
    if (t < 0.50)
        return lerp(float3(0.15, 0.80, 0.90), float3(0.95, 0.85, 0.15), (t - 0.25) * 4.0);
    if (t < 0.75)
        return lerp(float3(0.95, 0.85, 0.15), float3(0.95, 0.45, 0.10), (t - 0.50) * 4.0);
    return lerp(float3(0.95, 0.45, 0.10), float3(0.90, 0.12, 0.20), (t - 0.75) * 4.0);
}
#endif

SurfaceOut FSMain(VSOut input)
{
    float4 surfData = AURORA_TILE_LOAD(gWaterSurfaceData, input.position);
    if (surfData.w <= 0.5)
        discard;

    SurfaceOut outTarget;

#if WATER_DEBUG_VIEW
    uint debugMode = (uint)(gWaterSurface.debugAndMisc.x + 0.5);
    if (debugMode == 3u) {
        outTarget.color = float4(surfData.rgb, 1.0);
        return outTarget;
    }
    if (debugMode == 5u) {
        float3 tierCol  = QuadtreeLodColor(surfData.x);
        float3 gridCol  = lerp(tierCol, float3(0.98, 0.98, 0.98), saturate(surfData.y) * 0.75);
        outTarget.color = float4(gridCol, 1.0);
        return outTarget;
    }
    if (debugMode >= 6u) {
        outTarget.color = float4(surfData.rgb, 1.0);
        return outTarget;
    }
#endif

    float4 bodyAux    = AURORA_TILE_LOAD(gWaterBodyAux, input.position);
    float  waterDepth = AURORA_TILE_LOAD(gWaterClipDepth, input.position).x;
    float  mist       = bodyAux.g;
    bool   hasSeabed  = bodyAux.a > 0.5;

    float  thickness = surfData.x;
    float  foamMask  = surfData.y;
    float3 normal    = OctDecodeNormal(float2(surfData.z, surfData.w - 2.0));

    // Decode 16-bucket bodyAux.r unconditionally before the single-body fast path.
    uint packedAux  = (uint)floor(bodyAux.r * 16.0);
    bool isThinWall = (packedAux & 8u) != 0u;
    uint bodyIdx    = min(packedAux & 7u, 7u);

    // Scalar-uniform fast path on single-body views allows Apple M4 driver promotion to constant registers.
    float4 bScat, bShalAbs, bSssClar, bReflRefr, bFoamRough;
    if (gWaterSurface.display.w <= 1.5) {
        bScat      = gWaterSurface.bodyScattering[0];
        bShalAbs   = gWaterSurface.bodyShallowAndAbsorb[0];
        bSssClar   = gWaterSurface.bodySubsurfaceAndClarity[0];
        bReflRefr  = gWaterSurface.bodyReflectionRefraction[0];
        bFoamRough = gWaterSurface.bodyFoamAndRoughness[0];
    } else {
        bScat        = gWaterSurface.bodyScattering[bodyIdx];
        bShalAbs     = gWaterSurface.bodyShallowAndAbsorb[bodyIdx];
        bSssClar     = gWaterSurface.bodySubsurfaceAndClarity[bodyIdx];
        bReflRefr    = gWaterSurface.bodyReflectionRefraction[bodyIdx];
        bFoamRough   = gWaterSurface.bodyFoamAndRoughness[bodyIdx];
    }

    float3 deepCol     = bScat.xyz;
    float  sssWeight   = bScat.w;
    float3 shallowCol  = bShalAbs.xyz;
    float  absorbScale = max(bShalAbs.w, 0.01);
    float3 sssColor    = bSssClar.xyz;
    float  clarityDist = max(bSssClar.w, 0.1);
    float  fresnelPow  = bReflRefr.x;
    float  minRefl     = bReflRefr.y;
    float  ssrWeight   = bReflRefr.z;
    float  refractDist = bReflRefr.w;
    float3 foamTint    = bFoamRough.xyz;
    float  roughness   = clamp(bFoamRough.w, 0.02, 0.99);

#if WATER_DEBUG_VIEW
    if (debugMode == 1u) {
        float vis       = saturate(thickness / clarityDist);
        outTarget.color = float4(vis, 0.25 * (1.0 - vis), 1.0 - vis, 1.0);
        return outTarget;
    }
    if (debugMode == 2u) {
        outTarget.color = float4(normal * 0.5 + 0.5, 1.0);
        return outTarget;
    }
    if (debugMode == 4u) {
        outTarget.color = float4(foamMask.xxx, 1.0);
        return outTarget;
    }
#endif

    bool  reverseDepth  = gWaterSurface.depthPolicy.x > 0.5;
    bool  isFastPersp   = gWaterSurface.depthPolicy.z > 0.5;
    bool  hasSceneColor = gWaterSurface.sunColorAndHasSceneColor.w > 0.5;
    float t             = gWaterSurface.debugAndMisc.w;
    float projA         = gWaterSurface.depthPolicy.y;
    float projB         = gWaterSurface.depthPolicy.w;

    float  waterViewZ = 1.0;
    float3 waterWorld;
    if (isFastPersp) {
        float denom = waterDepth - projA;
        waterViewZ  = (abs(denom) > 1e-7) ? (projB / denom) : 1.0;
        waterWorld  = gWaterSurface.camera.xyz + input.rayDir * waterViewZ;
    } else {
        waterWorld = UnprojectWaterWorld(input.position.xy, waterDepth);
    }

    float3 toCamera      = gWaterSurface.camera.xyz - waterWorld;
    float  camDist       = length(toCamera);
    float3 viewDir       = camDist > 1e-4 ? toCamera / camDist : float3(0.0, 1.0, 0.0);
    bool   underwaterView = !isThinWall && (gWaterSurface.camera.y < waterWorld.y - 0.08) && (dot(normal, viewDir) < 0.0);
    float3 viewNormal    = underwaterView ? -normal : normal;
    float  fftRough      = bodyAux.b * 0.42;
    roughness            = saturate(sqrt(roughness * roughness + fftRough * fftRough));
    roughness            = lerp(roughness, max(roughness, 0.24), smoothstep(140.0, 520.0, camDist));

    float omNdotV = saturate(1.0 - saturate(dot(viewNormal, viewDir)));
    float fresnelTerm;
    if (abs(fresnelPow - 5.0) < 0.05) {
        float f2    = omNdotV * omNdotV;
        fresnelTerm = f2 * f2 * omNdotV;
    } else {
        fresnelTerm = SafePow(omNdotV, fresnelPow);
    }
    float fresnel = lerp(minRefl, 1.0, fresnelTerm);

    float3 sunDir     = SafeNormalize3(gWaterSurface.sunDirectionAndIntensity.xyz, float3(0.0, 1.0, 0.0));
    float3 sunLight   = gWaterSurface.sunColorAndHasSceneColor.rgb * gWaterSurface.sunDirectionAndIntensity.w;
    float3 skyHorizon = gWaterSurface.skyHorizonAndTime.rgb;
    float3 skyZenith  = gWaterSurface.skyZenithAndAmbient.rgb;
    float  ambient    = gWaterSurface.skyZenithAndAmbient.w;
    float  preExp     = gWaterSurface.exposure.x > 0.0 ? gWaterSurface.exposure.x : 1.0;
    float  invPreExp  = gWaterSurface.exposure.y > 0.0 ? gWaterSurface.exposure.y : 1.0;

    float2 screenUv    = input.position.xy * gWaterSurface.display.xy;
    float3 transmit    = 0.0;
    float  absorb      = 1.0;
    float3 scatterTint = deepCol;
    float3 waterBody   = deepCol;
    float  edgeFade    = 1.0;

    if (underwaterView) {
        float  snell        = smoothstep(0.62, 0.72, saturate(dot(viewNormal, viewDir)));
        float3 tirTint      = lerp(deepCol, shallowCol, 0.18) * (0.45 + 0.55 * ambient);
        float3 skyUp        = lerp(skyHorizon, skyZenith, saturate(viewDir.y * -0.8 + 0.5));
        float  sunDisc      = SafePow(saturate(dot(-viewDir, sunDir)), 48.0);
        float3 snellSky     = skyUp * exp(-max(thickness, 0.0) * absorbScale * 0.12) + sunLight * sunDisc * 1.4;
        float3 underwater   = lerp(tirTint, snellSky, snell);
        outTarget.color     = float4(min(max(underwater * preExp, 0.0), 65000.0), 1.0);
        return outTarget;
    }

    float cavityAo = 1.0;
    if (isThinWall) {
        // Seamless blend between base ocean optics and thin-wall emerald-olive upper-lip SSS across thickness [0.8, 6.0].
        float  baseAbsorb      = 1.0;
        float3 baseScatterTint = deepCol;
        float3 baseBody        = deepCol;
        float3 baseTrans       = 0.0;
        if (hasSeabed || !hasSceneColor) {
            baseAbsorb      = 1.0 - exp(-thickness * absorbScale);
            baseScatterTint = lerp(shallowCol, deepCol, saturate(baseAbsorb * 1.12));
            baseBody        = hasSceneColor ? baseScatterTint : (baseScatterTint + shallowCol * ((1.0 - baseAbsorb) * sssWeight * 0.25));
        }
        float  thinMask        = 1.0 - smoothstep(0.8, 6.0, thickness);
        float  effAbsorb       = max(absorbScale, 0.25);
        float3 absorbCoeff     = float3(2.4, 0.85, 0.50) * effAbsorb;
        float3 thinTransmit    = exp(-thickness * absorbCoeff);
        float  rawCavityAo     = lerp(0.18, 1.0, smoothstep(-0.75, 0.45, normal.y));
        cavityAo               = lerp(1.0, rawCavityAo, thinMask);
        float3 thinScatterTint = lerp(deepCol, lerp(deepCol, shallowCol, 0.18), saturate((1.0 - (1.0 - exp(-thickness * effAbsorb))) * 0.35)) * rawCavityAo;
        scatterTint            = lerp(baseScatterTint, thinScatterTint, thinMask);
        absorb                 = lerp(baseAbsorb, 1.0 - exp(-thickness * effAbsorb), thinMask);
        transmit               = thinTransmit * thinMask;

        if (hasSceneColor && hasSeabed) {
            float3 baseCoeff   = float3(0.68, 0.24, 0.14) * absorbScale;
            float  seabedBlend = 1.0 - smoothstep(22.0, 36.0, thickness);
            baseTrans          = exp(-thickness * baseCoeff) * seabedBlend;
            float2 baseUv      = screenUv;
            if (refractDist > 0.001) {
                float2 candUv = clamp(screenUv + normal.xz * (refractDist * 0.045 * saturate(thickness / clarityDist)), 0.002, 0.998);
                float  candD  = gSceneDepth.SampleLevel(gDepthSampler, candUv, 0);
                if (!IsBackgroundDepth(candD, reverseDepth) && (reverseDepth ? (candD <= waterDepth) : (candD >= waterDepth)))
                    baseUv = candUv;
            }
            float3 baseBg = gSceneColor.SampleLevel(gSceneColorSampler, baseUv, 0).rgb * invPreExp;
            baseBody      = baseBg * baseTrans + baseScatterTint * (1.0 - baseTrans);
            transmit      = lerp(baseTrans, thinTransmit, thinMask);
        }

        float3 thinBody = thinScatterTint;
        if (hasSceneColor) {
            float2 refractUv = screenUv;
            if (refractDist > 0.001) {
                float2 candUv = clamp(screenUv + normal.xz * (refractDist * 0.03), 0.002, 0.998);
                float  candD  = gSceneDepth.SampleLevel(gDepthSampler, candUv, 0);
                if (IsBackgroundDepth(candD, reverseDepth) || (reverseDepth ? (candD <= waterDepth) : (candD >= waterDepth)))
                    refractUv = candUv;
            }
            float3 refrBg = gSceneColor.SampleLevel(gSceneColorSampler, refractUv, 0).rgb * invPreExp;
            thinBody      = refrBg * float3(0.10, 0.36, 0.30) * (0.28 * thinTransmit) + thinScatterTint * (1.0 - thinTransmit * 0.28);
        }
        waterBody = lerp(baseBody, thinBody, thinMask);

        float  backLit       = SafePow(saturate(dot(viewDir, -sunDir)), 2.2);
        float3 oliveSssColor = lerp(sssColor, float3(0.14, 0.46, 0.28), 0.55);
        float3 thinSss       = sunLight * oliveSssColor * (backLit * sssWeight * thinMask * 0.95);
        waterBody += thinSss * max(thinTransmit, float3(0.16, 0.30, 0.22) * thinMask);
        edgeFade = 1.0;
    } else if (hasSceneColor) {
        if (hasSeabed) {
            float3 absorbCoeff = float3(0.68, 0.24, 0.14) * absorbScale;
            float  seabedBlend = 1.0 - smoothstep(22.0, 36.0, thickness);
            transmit           = exp(-thickness * absorbCoeff) * seabedBlend;
            absorb             = 1.0 - exp(-thickness * absorbScale);
            scatterTint        = lerp(shallowCol, deepCol, saturate(absorb * 1.12));

            float2 refractUv = screenUv;
            if (refractDist > 0.001) {
                float2 candidateUv = clamp(screenUv + normal.xz * (refractDist * 0.045 * saturate(thickness / clarityDist)), 0.002, 0.998);
                float  candDepth   = gSceneDepth.SampleLevel(gDepthSampler, candidateUv, 0);
                bool   behindWater = !IsBackgroundDepth(candDepth, reverseDepth) &&
                                     (reverseDepth ? (candDepth <= waterDepth) : (candDepth >= waterDepth));
                if (behindWater)
                    refractUv = candidateUv;
            }
            float3 refractedBg = gSceneColor.SampleLevel(gSceneColorSampler, refractUv, 0).rgb * invPreExp;

            if (!isThinWall && camDist < 95.0 && thickness > 0.03 && thickness < clarityDist * 2.0 && foamMask < 0.85) {
                float3 scenePos = waterWorld - viewDir * thickness;
                float  cFade    = smoothstep(0.03, 0.32, thickness) * (1.0 - smoothstep(clarityDist * 0.65, clarityDist * 1.85, thickness)) *
                                  exp(-thickness * 0.18) * (1.0 - smoothstep(60.0, 95.0, camDist)) * (1.0 - foamMask);
                float2 cUv1    = scenePos.xz * 0.14 + float2(t * 0.045, -t * 0.030);
                float2 cUv2    = float2(scenePos.x * 0.65 - scenePos.z * 0.76, scenePos.x * 0.76 + scenePos.z * 0.65) * 0.19 -
                                 float2(t * 0.036, t * 0.052);
                float c1      = gDetailTex.SampleLevel(gDetailSampler, cUv1, 0).a;
                float c2      = gDetailTex.SampleLevel(gDetailSampler, cUv2, 0).a;
                float caustic = SafePow(min(c1, c2), 1.35) * 1.65;
                refractedBg += sunLight * shallowCol * (caustic * cFade * 0.38 * max(sunDir.y, 0.15));
            }
            waterBody = refractedBg * transmit + scatterTint * (1.0 - transmit);
            edgeFade  = saturate(thickness * 10.0 + foamMask + mist * 0.5);
        }
    } else {
        absorb      = 1.0 - exp(-thickness * absorbScale);
        scatterTint = lerp(shallowCol, deepCol, saturate(absorb * 1.12));
        waterBody   = scatterTint + shallowCol * ((1.0 - absorb) * sssWeight * 0.25);
    }

    if (thickness > 26.0) {
        float abyssT = smoothstep(26.0, 44.0, thickness);
        scatterTint  = lerp(scatterTint, deepCol * 0.28, abyssT);
        waterBody    = lerp(waterBody, deepCol * 0.28, abyssT);
    }

    float  slopeSteep = saturate((1.0 - saturate(normal.y)) * 2.4);
    float3 sssDir     = SafeNormalize3(-sunDir + normal * 0.52, -sunDir);
    float  sssRaw     = saturate(dot(viewDir, sssDir));
    float  sssDot     = sssRaw * sssRaw * sssRaw;
    float  sssThinW = isThinWall ? (1.0 - smoothstep(0.8, 6.0, thickness)) : 0.0;
    float3 sssTint  = lerp(sssColor, lerp(sssColor, float3(0.14, 0.46, 0.28), 0.55), sssThinW);
    float  sssScale = lerp(1.0, 0.35, sssThinW);
    float3 sss        = sssDot * sssWeight * sssScale * sssTint * sunLight *
                        (0.35 + 0.65 * saturate(1.0 - thickness * 0.05) + slopeSteep * 0.55);
    waterBody += sss * (1.0 - transmit * 0.35) + scatterTint * (ambient * 0.18 * cavityAo);

    float3 reflDir = SafeNormalize3(reflect(-viewDir, normal), float3(0.0, 1.0, 0.0));
    float  skyGrad = sqrt(saturate(reflDir.y));
    float3 reflCol = lerp(skyHorizon * 1.05, skyZenith, skyGrad);
    float  sunRefl = saturate(dot(reflDir, sunDir));
    if (sunRefl > 0.84) {
        float sr2  = sunRefl * sunRefl;
        float sr4  = sr2 * sr2;
        float sr8  = sr4 * sr4;
        float sr16 = sr8 * sr8;
        float sr32 = sr16 * sr16;
        float sr48 = sr32 * sr16;
        float sr64 = sr32 * sr32;
        float sr128 = sr64 * sr64;
        float sr256 = sr128 * sr128;
        float sr512 = sr256 * sr256;
        reflCol += sunLight * (sr48 * 0.25 + sr512 * 1.8);
    }

    // 2-step jittered SSR starting directly from screenUv/waterViewZ (saves one VP matrix multiply).
    if (hasSceneColor && isFastPersp && ssrWeight > 0.01 && camDist < 42.0 && reflDir.y > -0.15 && reflDir.y < 0.18 &&
        foamMask < 0.65 && fresnel > 0.16) {
        float3 rayOrigin = waterWorld + normal * 0.06;
        float  rayLen    = 14.0;
        float4 clipEnd   = mul(gWaterSurface.viewProjection, float4(rayOrigin + reflDir * rayLen, 1.0));
        if (clipEnd.w > 1e-4) {
            float3 ndcEnd  = clipEnd.xyz / clipEnd.w;
            float2 startUv = screenUv;
            float2 endUv   = ndcEnd.xy * float2(0.5, gWaterSurface.display.z * 0.5) + 0.5;
            float  denomE  = ndcEnd.z - projA;
            if (ndcEnd.z >= 0.0 && ndcEnd.z <= 1.0 && abs(denomE) > 1e-7) {
                float startInvZ = 1.0 / max(abs(waterViewZ), 0.05);
                float endInvZ   = 1.0 / max(abs(projB / denomE), 0.05);
                float jitter    = frac(52.9829189 * frac(dot(input.position.xy, float2(0.06711056, 0.00583715))));
                for (uint step = 0u; step < 2u; ++step) {
                    float  marchT   = ((float)step + 0.35 + jitter * 0.50) * 0.5;
                    float2 sampleUv = lerp(startUv, endUv, marchT);
                    if (any(sampleUv < 0.004) || any(sampleUv > 0.996))
                        break;
                    float  rayZ   = 1.0 / lerp(startInvZ, endInvZ, marchT);
                    float  sDepth = gSceneDepth.SampleLevel(gDepthSampler, sampleUv, 0);
                    float  denomS = sDepth - projA;
                    if (!IsBackgroundDepth(sDepth, reverseDepth) && abs(denomS) > 1e-7) {
                        float sceneZ = abs(projB / denomS);
                        if (sceneZ < 55000.0 && rayZ >= sceneZ - 0.25 && rayZ <= sceneZ + max(1.6, rayZ * 0.14)) {
                            float3 sRgb     = gSceneColor.SampleLevel(gDepthSampler, sampleUv, 0).rgb * invPreExp;
                            float2 edge2    = min(sampleUv, 1.0 - sampleUv);
                            float  edgeFade = saturate(min(edge2.x, edge2.y) * 8.0);
                            float  elevFade = 1.0 - smoothstep(0.09, 0.18, max(reflDir.y, 0.0));
                            reflCol         = lerp(reflCol, sRgb, saturate(ssrWeight) * edgeFade * elevFade);
                            break;
                        }
                    }
                }
            }
        }
    }

    float3 halfVec   = SafeNormalize3(viewDir + sunDir, viewDir);
    float  ndoth     = saturate(dot(normal, halfVec));
    float  ndotl     = saturate(dot(normal, sunDir));
    float  tightSpec = DistributionGgx(ndoth, clamp(roughness * 0.60, 0.018, 0.45)) * 0.42;
    float  broadSpec = DistributionGgx(ndoth, clamp(roughness * 2.50, 0.09, 0.55)) * 0.06;
    float  specFoamDamp = 1.0 - smoothstep(0.22, 0.78, foamMask) * 0.90;
    float3 spec         = sunLight * (tightSpec + broadSpec) * ndotl * specFoamDamp;

    float3 color = lerp(waterBody, reflCol * cavityAo, fresnel) + spec;

    float3 foamCoreLit = foamTint * (skyHorizon * 0.40 + sunLight * (0.34 + 0.56 * ndotl)) * 0.90;
    float3 foamLit     = lerp(scatterTint * 0.35 + foamCoreLit * 0.65, foamCoreLit, smoothstep(0.15, 0.62, foamMask));
    color = lerp(color, foamLit, foamMask);
    if (mist > 0.001) {
        float3 mistTint = lerp(skyHorizon, sunLight * 0.3 + float3(0.92, 0.96, 1.0), 0.58);
        color = lerp(color, mistTint, saturate(mist * 0.52));
    }

    float aerialFog = smoothstep(260.0, 1150.0, camDist) * 0.62;
    color           = lerp(color, skyHorizon, aerialFog);

    if (hasSceneColor) {
        outTarget.color = float4(min(max(color * preExp, 0.0), 65000.0), edgeFade);
        return outTarget;
    }

    float alpha     = saturate(max(absorb, max(fresnel * 0.85, max(foamMask, mist * 0.4))));
    outTarget.color = float4(min(max(color * alpha * preExp, 0.0), 65000.0), alpha);
    return outTarget;
}

float4 VSReactive(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

ReactiveOut FSReactive(float4 position : SV_Position)
{
    float4 surfData = AURORA_TILE_LOAD(gWaterSurfaceData, position);
    if (surfData.w <= 0.5)
        discard;
    ReactiveOut outReactive;
    outReactive.reactive = 1.0;
    return outReactive;
}
