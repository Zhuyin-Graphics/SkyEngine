## MODIFIED Requirements

### Requirement: Instanced/Billboard Tiers, Wind/Character Deformation, Foliage Pass & GPU Culling

The Aurora vegetation render layer SHALL draw near cells as instanced meshes and far cells as merged/billboard patches with blended density LOD fade across tier boundaries, apply global wind-field deformation and bounded-actor character displacement from interaction buffers, render in a dedicated foliage-lit pass (blade attenuation, translucency, and shadow participation), and perform conservative inflated-bounds cell frustum/distance culling plus GPU per-instance frustum culling emitting per-cell indirect draws (skipping zero-instance cells) without affecting core cell residency or presence/density queries.
- `VegetationRenderFeature` SHALL normalize directional lights marked `aurora::RenderLightUnit::PHOTOMETRIC` by `1.f / aurora::PHYSICAL_LUMINANCE_SCALE` so foliage illumination matches physical EV100 scene lighting.
- `VegetationRenderFeature` SHALL suppress duplicate inline height fog (`baseParams.medium.x = 0.f`) whenever `viewStage.sceneMediumPassActive` (or `bb && bb->sceneMediumPassActive`) is true so Weather's `EnvironmentRenderFeature` applies scene fog/atmosphere once over foliage depth.
- `VegetationPass` (`gVegetation`) SHALL expose `FLOAT4 exposure` (`{preExposure, invPreExposure, 0, 0}`) populated from `SceneBlackboard::frameExposure` (falling back to `viewStage.preExposure` / `viewStage.invPreExposure`), and `VegetationFoliage.slang` SHALL scale final shaded foliage RGB by `preExposure` (defaulting to `1.0` when `<= 0`) clamped to `[0.0, 65000.0]`.

#### Scenario: Vegetation normalizes photometric sun light, avoids duplicate Weather fog, and applies Frame Pre-Exposure

- **WHEN** `VegetationRenderFeature` builds a foliage pass with a `PHOTOMETRIC` directional sun light (`120,000 lux`), active Weather medium (`sceneMediumPassActive = true`), and non-unit `preExposure`
- **THEN** `VegetationPassParams::sunDirection.w` carries `120000 / PHYSICAL_LUMINANCE_SCALE`, `VegetationPassParams::medium.x` is zeroed to suppress duplicate inline fog, `VegetationPassParams::exposure.xy` carries `{preExposure, invPreExposure}`, and `VegetationFoliage.slang` emits pre-exposed FP16-safe radiance
