#include <terrain/TerrainPass.slangh>

struct VSIn {
    float3 gridPos : POSITION; // x = gx, y = gz, z = skirtFlag (0 surface, 1 skirt)
};

struct VSOut {
    float4 position : SV_Position;
    float3 worldPos : TEXCOORD0;
    float4 lodInfo  : TEXCOORD1; // x = preferredLod, y = validTile, z = skirtFlag, w = morphFactor
};

uint HashTileLod(int tx, int tz, uint lod, uint mask)
{
    uint h = (asuint(tx) * 73856093u) ^ (asuint(tz) * 19349663u) ^ (lod * 83492791u);
    h ^= (h >> 16u);
    return h & mask;
}

bool LookupTileSlot(int tx, int tz, uint lod, out float4 atlasInfo)
{
    atlasInfo     = float4(0.0, 0.0, 0.0, 0.0);
    uint capacity = uint(round(gTerrain.atlasParams.z));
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
            float4 t1 = gTileTable[base + 1u];
            atlasInfo = float4(t1.x, t1.y, t1.z, float(lod));
            return true;
        }
    }
    return false;
}

bool ResolveTileForWorldXZ(float2 worldXZ, uint preferredLod, out float4 atlasInfo, out float2 localUV)
{
    float tileWorld = max(gTerrain.terrainOrigin.w, 1e-3);
    float2 rel      = (worldXZ - gTerrain.terrainOrigin.xz) / tileWorld;
    int tx          = int(floor(rel.x));
    int tz          = int(floor(rel.y));
    localUV         = frac(rel);

    uint lodCount = max(1u, uint(round(gTerrain.gridParams.z)));
    uint clamped  = min(preferredLod, lodCount - 1u);

    // Handle exact upper border of the rightmost/bottommost tile cleanly.
    if (LookupTileSlot(tx, tz, clamped, atlasInfo))
        return true;
    for (uint d = 1u; d < lodCount; ++d) {
        if (clamped >= d && LookupTileSlot(tx, tz, clamped - d, atlasInfo))
            return true;
        if (clamped + d < lodCount && LookupTileSlot(tx, tz, clamped + d, atlasInfo))
            return true;
    }

    // Check shared boundary neighbor when sitting exactly on a tile's max edge (frac == 0).
    if (localUV.x < 1e-4) {
        int ntx = tx - 1;
        if (LookupTileSlot(ntx, tz, clamped, atlasInfo)) {
            localUV.x = 1.0;
            return true;
        }
        for (uint d = 1u; d < lodCount; ++d) {
            if (clamped >= d && LookupTileSlot(ntx, tz, clamped - d, atlasInfo)) {
                localUV.x = 1.0;
                return true;
            }
            if (clamped + d < lodCount && LookupTileSlot(ntx, tz, clamped + d, atlasInfo)) {
                localUV.x = 1.0;
                return true;
            }
        }
    }
    if (localUV.y < 1e-4) {
        int ntz = tz - 1;
        if (LookupTileSlot(tx, ntz, clamped, atlasInfo)) {
            localUV.y = 1.0;
            return true;
        }
        for (uint d = 1u; d < lodCount; ++d) {
            if (clamped >= d && LookupTileSlot(tx, ntz, clamped - d, atlasInfo)) {
                localUV.y = 1.0;
                return true;
            }
            if (clamped + d < lodCount && LookupTileSlot(tx, ntz, clamped + d, atlasInfo)) {
                localUV.y = 1.0;
                return true;
            }
        }
    }
    if (localUV.x < 1e-4 && localUV.y < 1e-4) {
        int ntx = tx - 1;
        int ntz = tz - 1;
        if (LookupTileSlot(ntx, ntz, clamped, atlasInfo)) {
            localUV = float2(1.0, 1.0);
            return true;
        }
        for (uint d = 1u; d < lodCount; ++d) {
            if (clamped >= d && LookupTileSlot(ntx, ntz, clamped - d, atlasInfo)) {
                localUV = float2(1.0, 1.0);
                return true;
            }
            if (clamped + d < lodCount && LookupTileSlot(ntx, ntz, clamped + d, atlasInfo)) {
                localUV = float2(1.0, 1.0);
                return true;
            }
        }
    }

    atlasInfo = float4(0.0, 0.0, 0.0, 0.0);
    return false;
}

// Manual bilinear Load() on R32_SFLOAT Texture2DArray: portable across GPUs without R32F linear filter support and zero cross-slot bleed.
float SampleHeightFromAtlas(float4 atlasInfo, float2 localUV)
{
    int originX  = int(round(atlasInfo.x));
    int originY  = int(round(atlasInfo.y));
    int cellSize = max(2, int(round(atlasInfo.z)));
    int layer    = int(round(atlasInfo.w));

    float2 coord = saturate(localUV) * float(cellSize - 1);
    int2   p0    = min(int2(floor(coord)), int2(cellSize - 1, cellSize - 1));
    int2   p1    = min(p0 + int2(1, 1), int2(cellSize - 1, cellSize - 1));
    float2 f     = coord - float2(p0);

    float h00 = gHeightAtlas.Load(int4(originX + p0.x, originY + p0.y, layer, 0));
    float h10 = gHeightAtlas.Load(int4(originX + p1.x, originY + p0.y, layer, 0));
    float h01 = gHeightAtlas.Load(int4(originX + p0.x, originY + p1.y, layer, 0));
    float h11 = gHeightAtlas.Load(int4(originX + p1.x, originY + p1.y, layer, 0));

    float hx0 = lerp(h00, h10, f.x);
    float hx1 = lerp(h01, h11, f.x);
    return lerp(hx0, hx1, f.y);
}

float SampleWorldHeight(float2 worldXZ, uint preferredLod, out bool valid)
{
    float4 atlasInfo;
    float2 localUV;
    valid = ResolveTileForWorldXZ(worldXZ, preferredLod, atlasInfo, localUV);
    if (!valid)
        return gTerrain.morphParams.z;
    return SampleHeightFromAtlas(atlasInfo, localUV);
}

VSOut VSMain(VSIn input, uint instanceId : SV_InstanceID)
{
    float4 b0 = gVisibleBlocks[instanceId * 2u + 0u];
    float4 b1 = gVisibleBlocks[instanceId * 2u + 1u];

    float2 blockOrigin    = b0.xy;
    float  blockStep      = b0.z;
    float2 ringCenter     = b1.xy;
    float  ringHalfExtent = max(b1.z, 1e-3);
    uint   preferredLod   = uint(round(b1.w));

    float2 gridXY    = input.gridPos.xy;
    float  skirtFlag = input.gridPos.z;
    float2 worldXZ   = blockOrigin + gridXY * blockStep;

    bool  valid  = false;
    float height = SampleWorldHeight(worldXZ, preferredLod, valid);

    // Optional vertex geomorphing: blend odd vertices near ring outer edge toward the bracketing coarse edge.
    float morph = 0.0;
    if (gTerrain.atlasParams.w > 0.5 && valid) {
        float2 dVec  = abs(worldXZ - ringCenter);
        float  dNorm = max(dVec.x, dVec.y) / ringHalfExtent;
        float  start = clamp(gTerrain.morphParams.x, 0.0, 0.98);
        morph        = saturate((dNorm - start) / max(1.0 - start, 1e-3));

        uint gx = uint(round(gridXY.x));
        uint gz = uint(round(gridXY.y));
        bool oddX = (gx & 1u) != 0u;
        bool oddZ = (gz & 1u) != 0u;
        if (morph > 1e-4 && (oddX || oddZ)) {
            // Coarse quads split along the i10 <-> i01 diagonal, so odd-odd centers blend between (-step, +step) and (+step, -step).
            float2 offA = (oddX && oddZ) ? float2(-blockStep, blockStep) : float2(oddX ? -blockStep : 0.0, oddZ ? -blockStep : 0.0);
            float2 offB = (oddX && oddZ) ? float2(blockStep, -blockStep) : float2(oddX ? blockStep : 0.0, oddZ ? blockStep : 0.0);
            bool vA = false;
            bool vB = false;
            float hA = SampleWorldHeight(worldXZ + offA, preferredLod, vA);
            float hB = SampleWorldHeight(worldXZ + offB, preferredLod, vB);
            if (vA && vB) {
                height = lerp(height, 0.5 * (hA + hB), morph);
            }
        }
    }

    if (skirtFlag > 0.5) {
        height -= gTerrain.cameraPosition.w;
    }

    float3 worldPos = float3(worldXZ.x, height, worldXZ.y);
    VSOut output;
    output.position = mul(gTerrain.viewProjection, float4(worldPos, 1.0));
    // Clamp upstream shadow-caster depth to the cascade near plane (depth pancaking).
    if (gTerrain.morphParams.w > 0.5) {
        output.position.z = max(output.position.z, 0.0);
    }
    output.worldPos = worldPos;
    output.lodInfo  = float4(float(preferredLod), valid ? 1.0 : 0.0, skirtFlag, morph);
    return output;
}

// 2D Simplex gradient noise (Ashima / Gustavson) for isotropic organic micro-detail without square-grid or periodic artifacts.
float2 SimplexGrad2(float2 p)
{
    float h = frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
    float a = h * 6.2831853;
    return float2(cos(a), sin(a));
}

float3 SimplexNoise2DGrad(float2 p)
{
    const float K1 = 0.366025404; // (sqrt(3) - 1) / 2
    const float K2 = 0.211324865; // (3 - sqrt(3)) / 6

    float2 i  = floor(p + (p.x + p.y) * K1);
    float2 a  = p - i + (i.x + i.y) * K2;
    float  m  = step(a.y, a.x);
    float2 o  = float2(m, 1.0 - m);
    float2 b  = a - o + K2;
    float2 c  = a - 1.0 + 2.0 * K2;

    float2 ga = SimplexGrad2(i);
    float2 gb = SimplexGrad2(i + o);
    float2 gc = SimplexGrad2(i + 1.0);

    float3 h  = max(0.5 - float3(dot(a, a), dot(b, b), dot(c, c)), 0.0);
    float3 h2 = h * h;
    float3 h4 = h2 * h2;
    float3 g  = float3(dot(ga, a), dot(gb, b), dot(gc, c));

    float  val = 70.0 * dot(h4, g);
    float3 dh  = -8.0 * h2 * h * g;
    float2 grd = 70.0 * (dh.x * a + h4.x * ga + dh.y * b + h4.y * gb + dh.z * c + h4.z * gc);
    return float3(val, grd);
}

float3 AnalyticDetailFbm(float2 worldXZ)
{
    float3 n0 = SimplexNoise2DGrad(worldXZ * 0.065);
    float3 n1 = SimplexNoise2DGrad(worldXZ * 0.21 + float2(17.3, -11.9));
    float3 n2 = SimplexNoise2DGrad(worldXZ * 0.62 + float2(-23.1, 31.7));
    float  v  = n0.x * 0.55 + n1.x * 0.30 + n2.x * 0.15;
    float2 g  = n0.yz * (0.55 * 0.065) + n1.yz * (0.30 * 0.21) + n2.yz * (0.15 * 0.62);
    return float3(v, g);
}

float4 FSMain(VSOut input) : SV_Target
{
    if (input.lodInfo.y < 0.99)
        discard;

    uint   preferredLod = uint(round(input.lodInfo.x));
    float2 worldXZ      = input.worldPos.xz;

    float4 atlasInfo;
    float2 localUV;
    if (!ResolveTileForWorldXZ(worldXZ, preferredLod, atlasInfo, localUV))
        discard;

    // Sample smooth world-space normal via finite differences across the heightmap atlas.
    float delta = max(gTerrain.gridParams.x, gTerrain.gridParams.x * exp2(input.lodInfo.x));
    bool vL = false, vR = false, vD = false, vU = false;
    float hC = input.worldPos.y;
    float hL = SampleWorldHeight(worldXZ + float2(-delta, 0.0), preferredLod, vL);
    float hR = SampleWorldHeight(worldXZ + float2(delta, 0.0), preferredLod, vR);
    float hD = SampleWorldHeight(worldXZ + float2(0.0, -delta), preferredLod, vD);
    float hU = SampleWorldHeight(worldXZ + float2(0.0, delta), preferredLod, vU);
    if (!vL) hL = hC;
    if (!vR) hR = hC;
    if (!vD) hD = hC;
    if (!vU) hU = hC;
    float spanX  = (vL && vR) ? (2.0 * delta) : delta;
    float spanZ  = (vD && vU) ? (2.0 * delta) : delta;
    float3 normal = normalize(float3(-(hR - hL) / max(spanX, 1e-3), 1.0, -(hU - hD) / max(spanZ, 1e-3)));

    // Sample 4-layer splatmap at exact texel centers to guarantee zero cross-slot bleed.
    float2 atlasSize = max(gTerrain.atlasParams.xy, float2(1.0, 1.0));
    float  cellSize  = max(2.0, atlasInfo.z);
    float2 splatPx   = atlasInfo.xy + 0.5 + saturate(localUV) * (cellSize - 1.0);
    float3 splatUVW  = float3(splatPx / atlasSize, atlasInfo.w);
    float4 splat     = gSplatAtlas.SampleLevel(gSplatSampler, splatUVW, 0.0);
    float  wSum      = splat.x + splat.y + splat.z + splat.w;
    splat            = (wSum > 1e-4) ? (splat / wSum) : float4(1.0, 0.0, 0.0, 0.0);

    float4 mat0 = gTerrain.layerColors[0];
    float4 mat1 = gTerrain.layerColors[1];
    float4 mat2 = gTerrain.layerColors[2];
    float4 mat3 = gTerrain.layerColors[3];
    float3 albedo    = mat0.rgb * splat.x + mat1.rgb * splat.y + mat2.rgb * splat.z + mat3.rgb * splat.w;
    float  roughness = saturate(mat0.a * splat.x + mat1.a * splat.y + mat2.a * splat.z + mat3.a * splat.w);

    // Distance-attenuated isotropic procedural micro-detail & rock strata for crisp surface relief.
    float  viewDist   = length(gTerrain.cameraPosition.xyz - input.worldPos);
    float  detailFade = 1.0 - smoothstep(45.0, 260.0, viewDist);
    float3 detail     = AnalyticDetailFbm(worldXZ);
    float  strata     = 0.5 + 0.5 * sin(input.worldPos.y * 0.85 + detail.x * 2.4);

    float slopeRock = smoothstep(0.72, 0.36, normal.y);
    float rockMask  = saturate(splat.z + slopeRock * 0.65);
    albedo          = lerp(albedo, mat2.rgb * lerp(0.74, 1.08, strata), slopeRock * 0.52);
    albedo *= (1.0 + detail.x * lerp(0.08, 0.14, detailFade));

    // Analytic normal perturbation (C-infinity smooth, zero grid artifacts).
    if (detailFade > 0.01) {
        float amp = lerp(0.08, 0.24, rockMask) * detailFade;
        normal    = normalize(normal + float3(-detail.y * amp, 0.0, -detail.z * amp));
    }

    float3 toSun    = normalize(gTerrain.sunDirection.xyz);
    float3 viewDir  = normalize(gTerrain.cameraPosition.xyz - input.worldPos);
    float3 halfVec  = normalize(toSun + viewDir);
    float  ndotl    = saturate(dot(normal, toSun));
    float  ndoth    = saturate(dot(normal, halfVec));
    float  specPow  = lerp(48.0, 6.0, roughness);
    float  specTerm = pow(ndoth, specPow) * (1.0 - roughness) * 0.25 * ndotl;

    // Hemisphere ambient (sky blue from +Y, warm ground bounce from -Y).
    float3 skyAmb    = float3(0.32, 0.48, 0.74);
    float3 groundAmb = float3(0.16, 0.14, 0.11);
    float3 ambient   = lerp(groundAmb, skyAmb, normal.y * 0.5 + 0.5) * gTerrain.sunColor.a;

    float3 sunIrradiance = gTerrain.sunColor.rgb * gTerrain.sunDirection.w;
    float3 color         = albedo * (ambient + sunIrradiance * ndotl) + sunIrradiance * specTerm;

    // Exponential height fog from scene medium.
    float extinction = gTerrain.medium.x;
    if (extinction > 1e-6) {
        float dist      = min(viewDist, max(gTerrain.medium.w, 1.0));
        float hAbove    = max(0.0, input.worldPos.y - gTerrain.medium.y);
        float heightAtt = exp(-hAbove * max(gTerrain.medium.z, 0.0));
        float fogFactor = 1.0 - exp(-dist * extinction * heightAtt);
        color           = lerp(color, gTerrain.mediumColor.rgb, saturate(fogFactor));
    }

    float preExp = gTerrain.exposure.x > 0.0 ? gTerrain.exposure.x : 1.0;
    return float4(min(max(color * preExp, float3(0.0, 0.0, 0.0)), float3(65000.0, 65000.0, 65000.0)), 1.0);
}

void FSDepth(VSOut input)
{
    if (input.lodInfo.y < 0.99)
        discard;
}
