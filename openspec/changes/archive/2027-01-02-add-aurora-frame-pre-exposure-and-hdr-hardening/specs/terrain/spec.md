## MODIFIED Requirements

### Requirement: Aurora Clipmap Terrain Rendering, Per-LOD Atlases & Crack Stitching

The Aurora terrain render layer (`TerrainRender`, consuming core data solely through plain-data handoffs so `Terrain`/`Terrain.Static` remain free of Aurora/GPU headers) SHALL register a terrain feature processor owning per-LOD GPU heightmap and splatmap atlases updated incrementally as tile LODs stream in/out, own camera-snapped clipmap LOD block geometry rendered via instanced draws, stitch adjacent clipmap rings and differing tile LOD edges via skirts by default (with optional vertex geomorphing) while core world-space generation preserves shared boundary samples for seam-free CPU queries and collision, and bind terrain color/depth/shadow materials and techniques with height scale/offset, layer colors, and splatmap parameters without affecting LOD-independent CPU queries or physics collision.
- `TerrainRenderFeature` SHALL normalize directional lights marked `aurora::RenderLightUnit::PHOTOMETRIC` by `1.f / aurora::PHYSICAL_LUMINANCE_SCALE` so terrain illumination matches physical EV100 scene lighting without 10,000× over-brightening.
- `TerrainRenderFeature` SHALL suppress duplicate inline height fog (`params.medium.x = 0.f`) whenever `viewStage.sceneMediumPassActive` (or `bb && bb->sceneMediumPassActive`) is true so Weather's `EnvironmentRenderFeature` applies height fog and atmospheric scattering exactly once over terrain depth.
- `TerrainPass` (`gTerrain`) SHALL expose `FLOAT4 exposure` (`{preExposure, invPreExposure, 0, 0}`) populated from `SceneBlackboard::frameExposure` (falling back to `viewStage.preExposure` / `viewStage.invPreExposure`), and `TerrainClipmap.slang` SHALL scale final shaded terrain RGB by `preExposure` (defaulting to `1.0` when `<= 0`) clamped to `[0.0, 65000.0]`.

#### Scenario: Terrain normalizes photometric sun light, avoids duplicate Weather fog, and applies Frame Pre-Exposure

- **WHEN** `TerrainRenderFeature` builds an opaque clipmap pass with a `PHOTOMETRIC` directional sun light (`120,000 lux`), active Weather medium (`sceneMediumPassActive = true`), and non-unit `preExposure`
- **THEN** `TerrainPassParams::sunDirection.w` carries `120000 / PHYSICAL_LUMINANCE_SCALE`, `TerrainPassParams::medium.x` is zeroed to suppress duplicate inline fog, `TerrainPassParams::exposure.xy` carries `{preExposure, invPreExposure}`, and `TerrainClipmap.slang` emits pre-exposed FP16-safe radiance
