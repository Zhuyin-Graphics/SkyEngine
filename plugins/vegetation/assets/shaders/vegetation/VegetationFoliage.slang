//
// Dedicated foliage-lit vegetation shader: wind field deformation, bounded character interaction,
// near instanced 3D tufts + far billboard patches with density LOD fade, and subsurface translucency.
//

#include <vegetation/VegetationPass.slangh>

struct VSIn {
    float3 localPos : POSITION;
    float3 normal   : NORMAL;
    float4 uvMeta   : TEXCOORD0; // x = u [0..1], y = tipWeight [0..1], z = bladeVariation [0..1], w = isBillboard
};

struct VSOut {
    float4 position : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float4 uvMeta   : TEXCOORD2; // x = u, y = tipWeight, z = bladeVar, w = fadeAlpha
    float4 instMeta : TEXCOORD3; // x = speciesIdx, y = seedHash01, z = bendAmount, w = isBillboard
};

float GetInteractorStrength(uint idx)
{
    uint   vecIdx = idx >> 2u;
    uint   comp   = idx & 3u;
    float4 packed = gVegetation.interactorStrengths[vecIdx];
    if (comp == 0u) return packed.x;
    if (comp == 1u) return packed.y;
    if (comp == 2u) return packed.z;
    return packed.w;
}

VSOut VSMain(VSIn input, uint instanceId : SV_InstanceID)
{
    float4 inst0 = gVisibleInstances[instanceId * 2u + 0u]; // xyz = worldPos, w = scale
    float4 inst1 = gVisibleInstances[instanceId * 2u + 1u]; // x = yawRad, y = speciesIdx, z = fadeAlpha, w = seedHash01

    float3 instPos   = inst0.xyz;
    float  instScale = max(inst0.w, 0.05);
    float  yaw       = inst1.x;
    uint   species   = min(uint(round(inst1.y)), 3u);
    float  fadeAlpha = saturate(inst1.z);
    float  seedHash  = inst1.w;

    float4 baseCol   = gVegetation.speciesBaseColor[species];
    float4 dims      = gVegetation.speciesDims[species];
    float  windResp  = baseCol.a;
    float  specW     = max(dims.x, 0.1);
    float  specH     = max(dims.y, 0.1);
    float  tipWeight = saturate(input.uvMeta.y);

    // Smooth scale taper during tier cross-fade avoids hard popping while keeping opaque depth participation.
    float  tierScale = lerp(0.18, 1.0, fadeAlpha);
    float3 localP    = float3(input.localPos.x * specW * instScale * tierScale,
                              input.localPos.y * specH * instScale * tierScale,
                              input.localPos.z * specW * instScale * tierScale);

    float cs = cos(yaw);
    float sn = sin(yaw);
    float3 rotP = float3(localP.x * cs - localP.z * sn, localP.y, localP.x * sn + localP.z * cs);
    float3 rotN = normalize(float3(input.normal.x * cs - input.normal.z * sn, input.normal.y, input.normal.x * sn + input.normal.z * cs));

    // Global wind field: travelling macro gust wave + high-frequency tip flutter anchored at the root (tipWeight == 0).
    float  time       = gVegetation.cameraPosition.w;
    float3 windDir    = gVegetation.windDirStrength.xyz;
    float  windLen    = length(windDir.xz);
    float2 windDirXZ  = windLen > 1e-4 ? (windDir.xz / windLen) : float2(1.0, 0.0);
    float  windStr    = max(gVegetation.windDirStrength.w, 0.0);
    float  gustFreq   = gVegetation.windParams.x;
    float  turbScale  = gVegetation.windParams.y;
    float  stiffness  = max(gVegetation.windParams.z, 0.15);

    float  spatialPh  = dot(instPos.xz, windDirXZ) * turbScale + seedHash * 6.2831853;
    float  gustWave   = 0.65 + 0.35 * sin(time * gustFreq + spatialPh);
    float  flutter    = 0.25 * sin(time * (gustFreq * 3.1) + spatialPh * 2.3 + input.uvMeta.z * 6.2831853);
    float  bendFactor = (tipWeight * tipWeight) * (windStr * windResp / stiffness) * specH * instScale;
    float2 windDispXZ = windDirXZ * ((gustWave + flutter) * bendFactor * 0.55);

    // Bounded character interaction: bend nearby foliage smoothly radially outward and down away from actors.
    float2 pushXZ       = float2(0.0, 0.0);
    float  pushDown     = 0.0;
    float  totalBendMag = length(windDispXZ);
    uint   actorCount   = min(uint(round(gVegetation.mediumColor.a)), 16u);
    for (uint i = 0u; i < actorCount; ++i) {
        float4 actor = gVegetation.interactors[i];
        float  rad   = actor.w;
        if (rad <= 1e-3)
            continue;
        float  dy    = abs(instPos.y - actor.y);
        if (dy > rad + specH * instScale)
            continue;
        float2 dXZ   = instPos.xz - actor.xz;
        float  dLen  = length(dXZ);
        if (dLen < rad) {
            float  str   = GetInteractorStrength(i);
            float  fall  = pow(saturate(1.0 - dLen / rad), 1.45) * str;
            float2 outDir = dLen > 1e-4 ? (dXZ / dLen) : float2(cs, sn);
            float  reach  = specH * instScale * 0.85 * tipWeight * fall;
            pushXZ   += outDir * reach;
            pushDown += reach * 0.62 * tipWeight;
            totalBendMag += reach;
        }
    }

    float2 totalHoriz = windDispXZ + pushXZ;
    float  arcDrop    = min(0.45 * specH * instScale * tipWeight, dot(totalHoriz, totalHoriz) * 0.16 + pushDown);

    float3 worldPos = instPos + rotP + float3(totalHoriz.x, -arcDrop, totalHoriz.y);
    float3 bentNorm = normalize(rotN + float3(totalHoriz.x * 0.28, 0.25, totalHoriz.y * 0.28));

    VSOut output;
    output.position = mul(gVegetation.viewProjection, float4(worldPos, 1.0));
    // Clamp upstream shadow-caster depth to the cascade near plane (depth pancaking).
    if (gVegetation.windParams.w > 0.5) {
        output.position.z = max(output.position.z, 0.0);
    }
    output.worldPos = worldPos;
    output.normal   = bentNorm;
    output.uvMeta   = float4(input.uvMeta.x, tipWeight, input.uvMeta.z, fadeAlpha);
    output.instMeta = float4(float(species), seedHash, saturate(totalBendMag), input.uvMeta.w);
    return output;
}

// Procedural silhouette test shared by FSMain and FSDepth so near blades taper cleanly and
// far crossed billboards carve into a natural 7-blade grass tuft instead of rectangular cards.
bool PassesFoliageSilhouette(float u, float tipT, float isBillboard, float seedHash, float fadeAlpha, out float outRib)
{
    outRib = 1.0;
    if (fadeAlpha < 0.02)
        return false;

    if (isBillboard > 0.5) {
        bool  hit     = false;
        float bestRib = 0.0;
        [unroll]
        for (int b = 0; b < 7; ++b) {
            float bf    = float(b);
            float hRand = frac(sin(bf * 19.37 + seedHash * 97.13) * 437.545);
            float baseX = 0.14 + bf * 0.12 + (hRand - 0.5) * 0.04;
            float bH    = 0.56 + 0.44 * hRand;
            float lean  = (bf - 3.0) * 0.055 + (hRand - 0.5) * 0.04;
            if (tipT <= bH) {
                float localT = saturate(tipT / max(bH, 0.05));
                float bx     = baseX + lean * localT * localT;
                float halfW  = lerp(0.088, 0.008, pow(localT, 1.15));
                float d      = abs(u - bx);
                if (d <= halfW) {
                    hit     = true;
                    bestRib = max(bestRib, 1.0 - (d / max(halfW, 1e-3)) * 0.28);
                }
            }
        }
        outRib = bestRib;
        return hit;
    }

    float halfW = lerp(0.50, 0.03, pow(tipT, 1.35));
    float d     = abs(u - 0.5);
    if (d > halfW)
        return false;
    outRib = 1.0 - (d / max(halfW, 1e-3)) * 0.22;
    return true;
}

float4 FSMain(VSOut input) : SV_Target
{
    uint  species     = min(uint(round(input.instMeta.x)), 3u);
    float seedHash    = input.instMeta.y;
    float isBillboard = input.instMeta.w;
    float u           = input.uvMeta.x;
    float tipT        = saturate(input.uvMeta.y);
    float bladeVar    = input.uvMeta.z;
    float fadeAlpha   = input.uvMeta.w;

    float rib = 1.0;
    if (!PassesFoliageSilhouette(u, tipT, isBillboard, seedHash, fadeAlpha, rib))
        discard;

    float4 baseCol      = gVegetation.speciesBaseColor[species];
    float4 tipCol       = gVegetation.speciesTipColor[species];
    float  translucency = tipCol.a;

    // Root-to-tip foliage albedo gradient + deterministic per-instance & per-blade warm/cool variation.
    float3 albedo   = lerp(baseCol.rgb, tipCol.rgb, smoothstep(0.08, 0.90, tipT));
    float  hueShift = (seedHash - 0.5) * 0.16 + (bladeVar - 0.5) * 0.08;
    albedo *= float3(1.0 + hueShift * 0.85, 1.0 + hueShift * 0.30, 1.0 - hueShift * 0.45);
    albedo *= rib;

    // Gentle root-to-tip ambient occlusion grounds blades smoothly against the meadow terrain.
    float rootAo = lerp(0.54, 1.0, smoothstep(0.0, 0.68, tipT));

    float3 bladeN  = normalize(input.normal);
    float3 toSun   = normalize(gVegetation.sunDirection.xyz);
    float3 viewDir = normalize(gVegetation.cameraPosition.xyz - input.worldPos);
    if (dot(bladeN, viewDir) < 0.0) {
        bladeN = -bladeN;
    }

    // Bias foliage normals upward so grass integrates seamlessly with meadow lighting and backfaces never crush black.
    float3 upBiasedN = normalize(float3(bladeN.x, abs(bladeN.y) * 0.65 + 0.35, bladeN.z));
    float3 N         = normalize(lerp(float3(0.0, 1.0, 0.0), upBiasedN, 0.25 + 0.35 * tipT));

    // Dedicated foliage-lit shading: terrain-matched wrap diffuse + backlit subsurface translucency + soft tip sheen.
    float  wrapDiffuse = saturate((dot(N, toSun) + 0.55) / 1.55);
    float  sunFacing   = saturate(dot(-viewDir, toSun));
    float  backScatter = (0.12 + 0.88 * pow(sunFacing, 2.5)) * translucency * (0.20 + 0.80 * tipT);
    float3 halfVec     = normalize(toSun + viewDir);
    float  specSheen   = pow(saturate(dot(N, halfVec)), 22.0) * 0.10 * tipT * wrapDiffuse;

    float3 skyAmb        = float3(0.28, 0.40, 0.58);
    float3 groundAmb     = float3(0.16, 0.22, 0.10);
    float3 ambient       = lerp(groundAmb, skyAmb, saturate(N.y * 0.5 + 0.5)) * gVegetation.sunColor.a * (0.55 + 0.45 * rootAo);
    float3 sunIrradiance = gVegetation.sunColor.rgb * gVegetation.sunDirection.w;

    float3 transColor = lerp(tipCol.rgb, float3(0.45, 0.68, 0.16), 0.30);
    float3 color      = albedo * (ambient + sunIrradiance * wrapDiffuse * rootAo) +
                        transColor * (sunIrradiance * backScatter * 0.55) +
                        sunIrradiance * specSheen;

    // Exponential height fog from scene medium.
    float extinction = gVegetation.medium.x;
    if (extinction > 1e-6) {
        float dist      = min(length(input.worldPos - gVegetation.cameraPosition.xyz), max(gVegetation.medium.w, 1.0));
        float hAbove    = max(0.0, input.worldPos.y - gVegetation.medium.y);
        float heightAtt = exp(-hAbove * max(gVegetation.medium.z, 0.0));
        float fogFactor = 1.0 - exp(-dist * extinction * heightAtt);
        color           = lerp(color, gVegetation.mediumColor.rgb, saturate(fogFactor));
    }

    float preExp = gVegetation.exposure.x > 0.0 ? gVegetation.exposure.x : 1.0;
    return float4(min(max(color * preExp, float3(0.0, 0.0, 0.0)), float3(65000.0, 65000.0, 65000.0)), 1.0);
}

void FSDepth(VSOut input)
{
    float rib = 1.0;
    if (!PassesFoliageSilhouette(input.uvMeta.x, saturate(input.uvMeta.y), input.instMeta.w, input.instMeta.y, input.uvMeta.w, rib))
        discard;
}
