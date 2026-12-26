## Context

This design specifies the Phase 2C hybrid ocean anomaly architecture for `engine/water`, building on:
- Phase 1 (`openspec/specs/water/spec.md`): 3-cascade 256×256 JONSWAP Compute FFT, quadtree/octree soft-meshlet ocean LOD with GPU frustum + Hi-Z culling (`WaterMeshletCull.slang`), and TBDR `FrameSubpassChain` (`"water.depth"` → `"water.surface"` → optional `"water.tsaa.reactive"`).
- Phase 2A (`openspec/changes/add-water-fft-config-and-sync-codec`): authorable `OceanFftSettings`, shared CPU/GPU JONSWAP spectrum and `OceanFftCpuField` (`WaterPayload` v5, `WaterArchive` v4), and transactional binary sync codecs.

Today, `WaterDepth.slang` implements breaking waves and whirlpools purely as vertex offsets on the base ocean heightfield, and `OceanBodyParams::procedural` holds only a single global `BreakingWaveSettings` and a single global `WhirlpoolSettings`. Because `WaterSurface.slang` assumes `ny >= 0`, skips `bodyAux.r` decoding on its single-body fast path, and projects seabed caustics whenever `hasSeabed && thickness > 0.03`, overhanging breaking waves cannot be represented or shaded without self-intersection, normal flips, caustic bleed-through, or false underwater Snell's window shading.

## Goals / Non-Goals

**Goals:**
- Deliver dramatic breaking waves (hollow plunging barrels + trailing base-ocean foam) and deep steep-walled whirlpools with localized GPU cost and independent geometry fidelity.
- Reuse the existing TBDR water G-Buffer (`"water.depth"` → `"water.surface"` → `"water.tsaa.reactive"`) so base ocean, polar whirlpool funnels, and plunging wave ribbons share one optical shading pipeline (refraction, Beer-Lambert absorption, SSS, SSR, GGX specular, foam, fog) and automatic TSAA reactive marking.
- Guarantee watertight C1 continuity across whirlpool seams, FFT- and whirlpool-locked bottom edges on plunging wave ribbons, and GPU/CPU soft-meshlet hole-punch parity.
- Keep `centerXZ` aligned with `OceanWaterComponent`'s existing `ActorWorldOffset` translation behavior.
- Maintain exact CPU/GPU anomaly field parity inside `Water.Interface` (Core-only) so buoyancy, swimming, and surface drifters react naturally to whirlpool swirl/drawdown and breaking-wave surge.
- Provide pure-data VFX/audio emitter anchors (`EvaluateAnomalyEmitters`) ready for Phase 3 integration without introducing dependencies on `engine/particle` or `engine/audio`.
- Preserve SkyEngine architectural and coding constraints: no `throw`/`try`/`catch`, no `dynamic_cast`, `END` exclusive upper bounds on all enums, sole reflection ownership in `Water.Metadata` / `Water.World`, and headless `SKY_BUILD_WATER=OFF` builds.

**Non-Goals:**
- Full 3D Navier-Stokes / FLIP / SDF fluid simulation or marching-cubes ocean meshing.
- Multi-layer depth peeling or Order-Independent Transparency (OIT) in Subpass 0 (intentional **single-layer `D32` depth + thin-wall transmission** trade-off).
- Direct integration with `engine/particle`, `engine/audio`, `engine/terrain`, or rigid-body `Physics` (Phase 3 / separate bridges).
- Hand-coded custom inspector UI panels (all authoring goes through `Water.Metadata` + `ReflectedFormView` / `ReflectedInspectorPanel`).
- Shoreline spline-to-breaking-wave authoring tools (deferred to Phase 3; runtime consumes feature lists directly).
- Baking/authoring custom Vertex Animation Texture (VAT) assets in this change (Phase 2C uses **pure parametric curl deformation**; VAT remains a decoupled future extension).

## Decisions

### 1. Hybrid Topology Split

| Phenomenon | Mode | Geometry Owner | Rationale |
|---|---|---|---|
| Deep-sea whitecap / spilling breaker | `BreakingWaveMode::SPILLING` | Base FFT/Gerstner ocean mesh | Zero extra geometry; existing Jacobian + crest-elevation-gated `breakingEnergy` drives foam and spray anchors. |
| Hollow barrel / coastal plunging breaker | `BreakingWaveMode::PLUNGING_RIBBON` | Instanced procedural Ribbon/Tube template mesh | Topology aligns naturally with wave crest `(u)` and cross-section curl `(v)`; a few thousand triangles form a clean overhang with zero self-intersection. |
| Gentle shallow vortex | `WhirlpoolMode::HEIGHTFIELD` | Base ocean mesh | Low-slope drawdown requires no hole-punch or extra geometry. |
| Deep steep-walled whirlpool / maelstrom | `WhirlpoolMode::POLAR_FUNNEL` | Base ocean hole-punch + instanced Polar Funnel template mesh | Concentric radial rings `(r, theta)` align with contours and spiral flow, eliminating Cartesian diagonal aliasing and preserving distant silhouette fidelity via independent LOD. |

**Template Meshes (generated once per device in `WaterRenderFeature`, 4-tier distance-adaptive nonlinear static LOD, all `uint16_t`-safe, no hardware HS/DS tessellation):**
- **Plunging Ribbon Template** (unit grid `u in [0, 1]` along wave crest length, `v in [0, 1]` across wave profile with nonlinear `v` clustering across the high-curvature lip/trough region `v in [0.35, 0.78]`):
  - Tier 0: `144×72` (`dist/scale < 2.5`)
  - Tier 1: `96×48` (`< 5.5`)
  - Tier 2: `56×28` (`< 11.0`)
  - Tier 3: `28×16` (`>= 11.0`)
  Pure parametric continuous single-sheet S-fold free-surface curve `(s(v), y(v))`: back slope `[0..0.38]` → forward overhanging outer lip `[0.38..0.56]` → concave barrel roof & inner wall descending to suction trough `-0.18 * H` `[0.56..0.74]` → sweeping forward out of trough back to flat ocean `[0.74..1.00]`, driven by normalized lifecycle phase `p in [0, 1]`.
- **Polar Funnel Template** (unit polar ring mesh `(ringRatio u in [0, 1], angleRatio v in [0, 1])` with nonlinear radial spacing `r = pow(u, 1.65)` dense near core/funnel wall, sparse toward outer seam):
  - Tier 0: `64×128` (`dist/scale < 2.2`)
  - Tier 1: `40×80` (`< 5.0`)
  - Tier 2: `24×48` (`< 10.0`)
  - Tier 3: `12×24` (`>= 10.0`)

### 2. Coordinate Space, Bounds Padding, Overlap Rules & Legacy Compatibility

- **Coordinate Space (matching `OceanWaterComponent` convention)**:
  - `OceanWaterBody` evaluates anomalies in world XZ (`modelMatrix = Identity()`).
  - In `OceanWaterComponent::CreateBody` (`engine/water/adaptor/src/WaterBodyComponents.cpp`), `ActorWorldOffset(GetActor())`'s XZ translation is added to `params.procedural.whirlpool.centerXZ`, every `params.whirlpools[i].centerXZ`, and every `params.breakingWaves[i].centerXZ` (matching existing `params.boundsMin += offset` / `params.boundsMax += offset`). When the Ocean Actor is at the origin, local offset equals world XZ; translating the Actor shifts bounds and all authored anomalies together.
- **Vertical Bounds Padding & Anomaly Instance Frustum Culling**:
  - `OceanWaterBody::BuildRenderDraw` folds `max(drawdownDepth)` across all active whirlpools (including legacy fallback) and `max(waveHeight)` across all active breaking waves into `draw.whirlpoolDrawdown` and `draw.geometry.verticalBoundsPadding` so base ocean transition rings and wave feet are never prematurely frustum- or Hi-Z-culled.
  - `WaterRenderFeature` performs CPU-side `[0, w]` frustum culling against each active `POLAR_FUNNEL` and `PLUNGING_RIBBON` world AABB before emitting draw instances.
- **Multi-Instance Overlap Rules**:
  - `ValidateOceanAnomalies` explicitly rejects any pair of enabled `WhirlpoolMode::POLAR_FUNNEL` features whose `seamRadius` circles intersect (`distance(c_i, c_j) < seamRadius_i + seamRadius_j`), preventing hard-intersecting polar meshes. Outer influence zones `[seamRadius, outerRadius]` may overlap and compose additively.
  - Enabled `HEIGHTFIELD` whirlpools compose additively on the base ocean.
  - When a `PLUNGING_RIBBON` overlaps any whirlpool's influence zone, its bottom-edge seam blending evaluates `EvalOceanBaseDisplacement(worldXZ) + EvalWhirlpoolFunnelSum(worldXZ)` so its skirt tracks the depressed/sloped surface cleanly.
- **Legacy `OceanProceduralSettings` Compatibility**:
  - `OceanProceduralSettings::breakingWave` remains the global `SPILLING` crest/foam threshold control on the base ocean.
  - When `OceanBodyParams::whirlpools` is empty and `OceanProceduralSettings::whirlpool.enabled == true`, the legacy `whirlpool` is evaluated as a single `WhirlpoolMode::HEIGHTFIELD` whirlpool.
  - When `OceanBodyParams::whirlpools` is non-empty, `OceanBodyParams::whirlpools` is authoritative and legacy `OceanProceduralSettings::whirlpool` is ignored (preventing double drawdown).

### 3. Watertight Seam, Hole-Punch Parity & Post-Plunge Foam Trail

**Polar Funnel Whirlpool (`POLAR_FUNNEL`):**
- Each feature defines `coreRadius < seamRadius < outerRadius`, with `seamRadius = clamp(seamRadiusRatio, 0.55f, 0.90f) * outerRadius` (default `0.78f * outerRadius`).
- **GPU Meshlet Cull (`WaterMeshletCull.slang`)**: Upload active `POLAR_FUNNEL` hole descriptors `(centerX, centerZ, seamRadius, enabledFlag)` via fixed UBO array. If all 4 XZ corners of a base ocean meshlet AABB lie strictly inside `seamRadius - xzPad` for any active `POLAR_FUNNEL` whirlpool, return early (zero VS/FS work).
- **CPU Soft-Meshlet Fallback Parity**: When GPU compute storage buffers are unavailable and `WaterRenderFeature` falls back to CPU soft-meshlet expansion, run the exact same inner-AABB hole-punch check (`seamRadius - xzPad`) on CPU so GPU and CPU paths match.
- **Fragment Seam Discard (`WaterDepth.slang`)**: For base ocean fragments overlapping `[0, outerRadius]` around a `POLAR_FUNNEL`, discard pixels with `dist < seamRadius`.
- **Shared C1 Continuity**: Base ocean vertices (`r in [seamRadius, outerRadius]`) and polar funnel vertices (`r in [0, seamRadius + overlapEpsilon]`, where small `overlapEpsilon` prevents float micro-cracks) both call the exact same shared Slang helpers `EvalOceanBaseDisplacement(worldXZ)` and `EvalWhirlpoolFunnel(worldXZ)`. The radial envelope decays with zero value and zero radial derivative at `outerRadius`.
- **Center Transition & Singularity Masking**: Inside `seamRadius`, smoothly attenuate base FFT displacement toward `0.15..0.25` as `r -> coreRadius` while blending polar spiral secondary waves `sin(n * theta + k * log(max(r, r0)) - omega * t)` and spiral foam streaks. Strong Beer-Lambert depth absorption plus throat `mistFactor` conceal the polar apex cleanly.

**Plunging Ribbon Breaking Wave (`PLUNGING_RIBBON`):**
- **Synchronized OBB Hole-Punch (`holeActive` bit `4u`)**: Just like `POLAR_FUNNEL` eliminates interior seam artifacts, active drawn `PLUNGING_RIBBON` instances (`enabled`, `PLUNGING_RIBBON`, `peakAmp >= 0.03f`, and CPU-frustum visible) punch an oriented bounding box (OBB) hole in the base ocean (`halfL = crestLength * 0.5`, `halfW = wavelength * 0.5`). `WaterRenderFeature` marks `holeActive` bit `4u` in `breakingTiming[i].w` and populates `breakingHolesPosDir[8]` / `breakingHolesExtents[8]` / `anomalyHoleCounts.y` **strictly for actually drawn ribbons**, so culled or dying (`peakAmp < 0.03f`) ribbons never leave an unpatched hole.
- **GPU & CPU Soft-Meshlet OBB Culling + FS Discard**: `WaterMeshletCull.slang` and the CPU soft-meshlet fallback cull base ocean meshlets whose 4 XZ corners all satisfy `abs(c) < halfL - xzPad && abs(s) < halfW - xzPad` in a ribbon's local `(right, dir)` frame. The base ocean fragment shader in `WaterDepth.slang` discards pixels with `(flags & 4u) != 0u && abs(c) < halfL && abs(s) < halfW`.
- **Single-Sheet C1 Plateau Profile (No `skirtSink` Hack)**: Remove the legacy `skirtSink = -0.22` hack. Expand the Ribbon footprint slightly beyond the punched OBB (`overlap = max(0.30, min(halfL, halfW) * 0.025)`) and apply a C1 plateau crest envelope `1 - smoothstep(0.68, 0.96, |c| / halfL)` paired with `1 - smoothstep(0.84, 1.0, |s| / (0.94 * halfW))` so all four outer perimeter edges lie exact-tangent on `EvalOceanBaseDisplacement(worldXZ) + EvalWhirlpoolFunnelSum(worldXZ)`. The interior profile traces a continuous single-sheet thin-lip compact upper-crescent 8-knot Catmull-Rom curve.
- **Base-Ocean Foam Trail**: In the base ocean fragment shader of `WaterDepth.slang`, iterate active `PLUNGING_RIBBON` breaking waves (up to `MAX_OCEAN_BREAKING_WAVES = 8`) and accumulate decaying post-plunge whitewater foam in the impact/bore zone behind the lip (scaled by `trailLength`, `foamIntensity`, and lifecycle phase) directly into `totalFoam` — zero extra pass or decal buffer required.
- When a feature crosses its plunge impact window with `emitImpactRipple == true`, `OceanWaterBody` emits a deduplicated `WaveDisturbance` once per `(featureIndex, cycleIndex)` into its attached `WaveParticleSimulator`.

### 4. Zero-Bandwidth Full-Sphere Normals, 16-Bucket `bodyAux.r`, Caustic Suppression & TSAA Reactive

- **Octahedral Normal Encoding**: Upgrade `surfaceData.zw` (`RGBA16_SFLOAT`) in `WaterDepth.slang` and `WaterSurface.slang` from hemisphere `(n.x, n.z + 2.0)` to unit octahedral encoding `(oct.x, oct.y + 2.0)`. Since octahedral components lie in `[-1, 1]`, `oct.y + 2.0` lies in `[1, 3]`, strictly preserving the existing `surfData.w <= 0.5` background-discard sentinel with **zero additional render target bandwidth or attachment count changes**.
- **Automatic TSAA Reactive Coverage**: Because Polar Funnel and Plunging Ribbon render into the unified Subpass 0 `gWaterSurfaceData` target with `surfData.w in [1.0, 3.0] > 0.5`, Subpass 2 (`water.tsaa.reactive`, `FSReactive`) automatically outputs `reactive = 1.0` for all anomaly pixels, preventing temporal ghosting on fast-spinning whirlpool spirals and curling wave lips with zero extra pass work.
- **16-Bucket `bodyAux.r` Thin-Wall Flag Encoding**:
  - `WaterDepth.slang` writes `bodyAux.r = (float(bodyIdx) + (isThinWall ? 8.0 : 0.0) + 0.5) / 16.0` into `RGBA8_UNORM` (16 evenly spaced buckets, lossless quantization).
  - `WaterSurface.slang` decodes unconditionally **before** the single-body fast path (`gWaterSurface.display.w <= 1.5`):
    ```hlsl
    uint packedAux  = (uint)floor(bodyAux.r * 16.0);
    bool isThinWall = (packedAux & 8u) != 0u;
    uint bodyIdx    = min(packedAux & 7u, 7u);
    ```
    so single-body ocean views still honor `isThinWall`.
- **Double-Sided Thin-Wall SSS, Underwater Guard & Caustic Suppression**:
  - Render `PLUNGING_RIBBON` draws with `CullMode::NONE` in Subpass 0, flipping the shading normal by `SV_IsFrontFace` and writing analytic `barrelThickness` into `surfaceData.x` with `isThinWall = true`.
  - Guard `underwaterView` in `WaterSurface.slang`:
    `bool underwaterView = !isThinWall && (gWaterSurface.camera.y < waterWorld.y - 0.08) && (dot(normal, viewDir) < 0.0);`
    so an above-water camera looking up at an overhanging plunging-wave lip (`n.y < 0`) never triggers underwater Snell's window/TIR shading.
  - Suppress seabed caustics projection when `isThinWall == true` (`!isThinWall && ...`). Attenuate and green-filter background sky refraction inside the thin-wall branch (`refrBg * float3(0.10, 0.36, 0.30) * (0.28 * thinTransmit)`) so raw bright gray sky from `gSceneColor` never bleeds through as a glowing cyan band; backlit emerald-olive glow comes primarily from the thin-wall SSS term driven by `barrelThickness`, even when `hasSeabed == false`.
- **Single-Layer Depth Trade-off (Intentional)**: Subpass 0 retains a single `D32` depth buffer and does not perform multi-layer OIT or dual depth peeling; the near plunging sheet overwrites the covered base-ocean depth pixel and refracts the capped half-res scene copy through its thin-wall thickness model.

### 5. Pass Resource Binding Contract (Fixed ConstantBuffer Arrays)

To guarantee cross-backend portability (Vulkan/Metal/D3D12), avoid new descriptor bindings or StorageBuffer dependencies, and keep CPU fallback parity simple, anomaly data uses **fixed-size ConstantBuffer arrays** in existing `AURORA_SHADER_PASS` headers:
- `WaterMeshletCullPass.h`: add `whirlpoolHoles` (`float4[4]`: `centerX, centerZ, seamRadius, enabledFlag`), `breakingHolesPosDir` (`float4[8]`: `centerX, centerZ, dirX, dirZ`), `breakingHolesExtents` (`float4[8]`: `halfL, halfW, enabledFlag, 0`), and `anomalyHoleCounts` (`float4`: `x = whirlpoolHoleCount`, `y = breakingHoleCount`).
- `WaterDepthPass.h`: add fixed UBO arrays encoding up to 4 active whirlpools and up to 8 active breaking waves (with `holeActive` bit `4u` in `breakingTiming[i].w`), plus anomaly draw metadata (draw kind / active instance index), reusing the existing `WaterDepthPass` binding set across base ocean, polar funnel, and plunging ribbon draws inside Subpass 0.

### 6. Architecture & Exact Public Data Contracts

All pure contracts and CPU evaluators live in `engine/water/core` (`Water.Interface`, linking only `Core`):
- New header/source: `engine/water/core/include/water/body/OceanAnomaly.h` and `engine/water/core/src/body/OceanAnomaly.cpp`.
- Constants in `WaterStateLimits`:
  - `MAX_OCEAN_WHIRLPOOLS = 4`
  - `MAX_OCEAN_BREAKING_WAVES = 8`
- Enums (exclusive `END` sentinel):
  - `enum class BreakingWaveMode : uint32_t { SPILLING = 0, PLUNGING_RIBBON = 1, END = 2 };`
  - `enum class WhirlpoolMode : uint32_t { HEIGHTFIELD = 0, POLAR_FUNNEL = 1, END = 2 };`
  - `enum class WaterAnomalyEmitterKind : uint32_t { BREAKING_LIP = 0, BREAKING_IMPACT = 1, WHIRLPOOL_RIM = 2, WHIRLPOOL_THROAT = 3, END = 4 };`
  - `WaterDebugView`: insert `ANOMALY_PATCHES` immediately before `END` (`END = 13`).
- Structs:
  - `OceanWhirlpoolFeature`: `enabled` (`false`), `mode` (`POLAR_FUNNEL`), `centerXZ` (`{}`), `outerRadius` (`32.f`), `coreRadius` (`3.5f`), `seamRadiusRatio` (`0.78f`, valid `[0.55f, 0.90f]`), `tangentialSpeed` (`8.f`), `inflowSpeed` (`2.f`), `drawdownDepth` (`6.f`), `spiralArms` (`4`), `spiralTwist` (`2.5f`), `spiralWaveAmp` (`0.35f`), `foamIntensity` (`0.85f`), `throatMist` (`0.65f`), `seed` (`1`).
  - `OceanBreakingWaveFeature`: `enabled` (`false`), `mode` (`PLUNGING_RIBBON`), `centerXZ` (`{}`), `directionXZ` (`{1.f, 0.f}`), `crestLength` (`36.f`), `wavelength` (`18.f`), `waveHeight` (`4.5f`), `curlStrength` (`0.85f`), `barrelThickness` (`0.65f`), `phase` (`0.5f`), `cycleDuration` (`8.f`), `phaseOffset` (`0.f`), `autoLoop` (`true`), `foamIntensity` (`0.9f`), `sprayIntensity` (`0.75f`), `trailLength` (`14.f`), `emitImpactRipple` (`false`).
  - `OceanAnomalyFieldSample`: `heightOffset` (`0.f`), `slopeXZ` (`{}`), `velocityXZ` (`{}`), `foamFactor` (`0.f`), `fftAttenuation` (`1.f`), `insideOuter` (`false`), `insideSeam` (`false`).
  - `WaterAnomalyEmitter`: `kind` (`BREAKING_LIP`), `position` (`{}`), `direction` (`{0.f, 1.f, 0.f}`), `velocity` (`{}`), `intensity` (`0.f`), `width` (`0.f`), `sourceIndex` (`0`).
  - `BreakingWaveVerticalInterface`: `heightOffset` (`0.f`), `normal` (`{0.f, 1.f, 0.f}`), `velocityXZ` (`{}`), `foamFactor` (`0.f`), `isCeiling` (`false`).
  - `BreakingWaveWaterInterval`: `bottomOffset` (`0.f`), `topOffset` (`0.f`), `isBaseSea` (`false`), `bottomInterface`, `topInterface`.
  - `BreakingWaveColumnSample`: `MAX_INTERFACES = 4`, `MAX_INTERVALS = 2`, `interfaces`, `interfaceCount`, `intervals`, `intervalCount`, `foamFactor`, `insideOuter`, `insideSeam`, `hasOverhang`.
  - `OceanAnomalySyncState`: `std::vector<OceanWhirlpoolFeature> whirlpools;`, `std::vector<OceanBreakingWaveFeature> breakingWaves;`.
- Pure functions:
  - `ValidateOceanWhirlpoolFeature(const OceanWhirlpoolFeature &value)`
  - `ValidateOceanBreakingWaveFeature(const OceanBreakingWaveFeature &value)`
  - `ValidateOceanAnomalies(std::span<const OceanWhirlpoolFeature> whirlpools, std::span<const OceanBreakingWaveFeature> breakingWaves)`
  - `ResolveBreakingWavePhase(const OceanBreakingWaveFeature &feature, double wavePhaseSeconds) noexcept`
  - `EvaluateBreakingWaveProfilePoint(float v, float localPhase, float halfW, float waveHeight, float curlStrength, float barrelThickness) noexcept`
  - `EvaluateWhirlpoolField(const OceanWhirlpoolFeature &feature, const Vector2 &worldXZ, double wavePhaseSeconds) noexcept`
  - `EvaluateBreakingWaveField(const OceanBreakingWaveFeature &feature, const Vector2 &worldXZ, double wavePhaseSeconds) noexcept`
  - `EvaluateBreakingWaveColumn(const OceanBreakingWaveFeature &feature, const Vector2 &worldXZ, double wavePhaseSeconds) noexcept`
  - `EvaluateBreakingWaveFieldAtPoint(const OceanBreakingWaveFeature &feature, const Vector3 &worldPos, float baseElevation, double wavePhaseSeconds) noexcept`
  - `EvaluateAnomalyEmitters(std::span<const OceanWhirlpoolFeature> whirlpools, std::span<const OceanBreakingWaveFeature> breakingWaves, float baseElevation, double wavePhaseSeconds, std::vector<WaterAnomalyEmitter> &out)`
- Integration fields:
  - `OceanBodyParams`: `std::vector<OceanWhirlpoolFeature> whirlpools;` and `std::vector<OceanBreakingWaveFeature> breakingWaves;`.
  - `WaterRenderBodyDraw`: fixed-capacity `std::array<OceanWhirlpoolFeature, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS> whirlpools{}; uint32_t whirlpoolCount = 0;` and `std::array<OceanBreakingWaveFeature, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES> breakingWaves{}; uint32_t breakingWaveCount = 0;`.
  - `WaterBodySyncState`: `std::optional<OceanAnomalySyncState> oceanAnomalies;`.

### 7. Risks / Trade-offs

- **Seam mismatch between base ocean and polar funnel**: Mitigated by calling identical `EvalOceanBaseDisplacement` + `EvalWhirlpoolFunnel` helpers on both sides of `seamRadius`, adding `overlapEpsilon` on the funnel rim, and testing with `WaterDebugView::ANOMALY_PATCHES` and `Water.NativeTest`.
- **Single-layer depth limitation under overlapping breaking wave lips**: Documented intentional trade-off; plunging crest overwrites background ocean depth and uses thin-wall Beer-Lambert transmission and backlit SSS without introducing expensive OIT passes.
- **Octahedral precision & `bodyAux.r` quantization**: `RGBA16_SFLOAT` delivers sub-degree precision across the full sphere, and `RGBA8_UNORM` 16-bucket packing centers each bucket at `(k + 0.5) / 16.0` (spacing of 16 code values per bucket), guaranteeing lossless decode across all backends.
- **Impact ripple feedback loop**: Deduplicated per `(featureIndex, cycleIndex)` so an impact window emits at most one `WaveDisturbance`.

### 8. Migration & Versioning

- **Prerequisite**: Phase 2A (`add-water-fft-config-and-sync-codec`: `WaterPayload` v5, `WaterArchive` v4).
- **Wire & Archive Versions**:
  - `WaterPayload::VERSION`: bump `5 -> 6` (adds anomaly arrays and validates canonical bool bytes, enum `< END` bounds, count caps, radii, and non-overlapping `POLAR_FUNNEL` `seamRadius` circles).
  - `WaterArchive` format version: bump `4 -> 5` (serializes `OceanBodyParams` anomaly lists and `WaterBodySyncState::oceanAnomalies`). Legacy/corrupted payloads are rejected explicitly without mutating destination objects.
- **Metadata & Editor UI**:
  - `Water.Metadata` (`RegisterWaterMetadata`) is the sole reflection owner for `BreakingWaveMode`, `WhirlpoolMode`, `WaterAnomalyEmitterKind`, `OceanWhirlpoolFeature`, and `OceanBreakingWaveFeature`, driving generic `ReflectedFormView` / `ReflectedInspectorPanel`.
  - `Water.Editor` registers `View -> Water Debug` actions for all `WaterDebugView` modes (`0..12`, `END = 13`) including `WaterDebugView::ANOMALY_PATCHES`.
- **Shader Cook Inventory (`engine/water/resources.json`)**:
  - Register all new anomaly shader programs/entries and `WATER_DEBUG_VIEW` boolean variants for `vulkan`, `metal`, and `d3d12`.
