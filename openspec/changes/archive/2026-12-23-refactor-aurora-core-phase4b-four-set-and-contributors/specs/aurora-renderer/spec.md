## ADDED Requirements

### Requirement: 4-Set scene binding contract and Android sampled-image budget
Aurora SHALL organize scene shader bindings into four non-colliding descriptor sets: Set 0 for frame/view-invariant read-only state (`GlobalBlock`, `SceneLightingPass`, `SceneEnvironmentPass`, and consumer `SceneGiPass`), Set 1 as an independent per-pass local binding space starting at binding 0, Set 2 for material parameters and textures, and Set 3 for per-draw/batch transforms including previous-frame skinning and instance transforms. Built-in scene material shaders SHALL stay within the Android Vulkan 1.1 minimum limit of 16 active sampled images per shader stage.

#### Scenario: Compact VCT volume and GI producer isolation satisfy the 16-texture budget
- **WHEN** `LitPbr.slang`, `Lit.slang`, `BuildingFacade.slang`, `Transparent.slang`, and `Water.slang` compile for SPIR-V, DXIL, and MSL
- **THEN** `SceneGiPass` exposes only consumer GI bindings (`gSceneGi`, `gGiIrradiance`, `gGiDistance`, `gGiVctVolume`, `gGiSampler`) in Set 0, with all 7 VCT hierarchy levels packed into the single `gGiVctVolume` atlas
- **AND** GI/VCT producer-only buffers and textures (`gGiNodes`, `gGiTriangles`, `gGiInstances`, `gGiRays`, `gVctSource`, `gVctTransforms`) live exclusively in `SceneGiTracePass` in Set 1
- **AND** every built-in material shader declares at most 16 active sampled images (with `LitPbr.slang` using 13).

#### Scenario: Independent per-pass Set 1 without OpaquePass fallback hacks
- **WHEN** transparent materials (`Transparent.slang`, `Water.slang`) and opaque materials (`Lit.slang`, `LitPbr.slang`) are bound by `DrawBindingContext`
- **THEN** `TransparentPass` binds at Set 1 bindings `0..3` without colliding with Set 0 lighting, environment, or GI resources
- **AND** `Transparent.slang` and `Water.slang` include `TransparentPass.slangh` directly rather than `OpaquePass.slangh`
- **AND** dead `ScenePass.h` / `ScenePass.slangh` is removed from Aurora shader exports.

#### Scenario: Previous-frame instance motion vectors for instanced TSAA draws
- **WHEN** an instanced draw updates its instance transforms across consecutive TSAA frames with matching instance count
- **THEN** `SceneTsaaRenderer` uploads and binds previous-frame instance transforms to Set 3 `gPreviousInstanceTransforms` (`PreviousInstanceBatch`)
- **AND** `Motion.slang` (`INSTANCED` variant) computes `oldWorld` using `gPreviousInstanceTransforms` without invalidating temporal motion.

### Requirement: Pipeline-owned SceneMedium and Core decoupling
Aurora SHALL own `SceneMedium`, `SceneMediumLayout`, and `ISceneMediumProvider` inside `Aurora.Pipeline.Static` rather than `Aurora.Core.Static` / `Aurora.Renderer.Interface`, sharing per-view medium data, LUT handles, and shadow cascade plans through `SceneBlackboard`.

#### Scenario: Aurora Core compiles without SceneMedium coupling
- **WHEN** `Aurora.Renderer.Interface` and `Aurora.Core.Static` are built
- **THEN** neither `IRenderFeature.h` nor `IRenderStageContributor.h` includes `SceneMedium.h` or declares `DescribeMedium`
- **AND** `SceneRenderPipeline` queries `ISceneMediumProvider` via zero-RTTI `ISceneRenderExtension::QueryExtensionInterface` and publishes resolved medium data and LUT handles on `SceneBlackboard` for Weather, Terrain, Vegetation, and Particle contributors.

### Requirement: Multi-stage external contributors with zero-copy snapshots and idempotent imports
Terrain, Vegetation, Weather, and Particle render features SHALL implement `IRenderStageContributor` with typed zero-copy `ISceneExtensionSnapshot` payloads (preserving wire-format fallback) and idempotent `ImportBuffer` / `ImportPersistentImage` without manual `cachedGraphId` or dummy-upload probes.

#### Scenario: Terrain and Vegetation participate in compute, CSM shadow, and opaque stages
- **WHEN** Terrain and Vegetation contributors execute inside `SceneRenderPipeline`
- **THEN** both prepare persistent buffers/atlases and run culling in `RenderStage::PRE_VIEW_COMPUTE`, cast shadows into the active CSM `shadowAtlas` via their `FSDepth` shaders in `RenderStage::SHADOW`, and render opaque geometry in `RenderStage::OPAQUE` before decals, GTAO, sky/medium, and transparent stages
- **AND** `engine/templates/game/configs/modules_game.json` registers the Terrain and Vegetation render modules.

#### Scenario: Weather and Particle preserve TSAA reactive ordering without graph-ID probes
- **WHEN** Weather (`SKY_AND_MEDIUM`) and Particle (`PRE_VIEW_COMPUTE | TRANSPARENT`) execute with or without TSAA
- **THEN** `GpuParticleSimulator` runs batched compute simulation in `PRE_VIEW_COMPUTE` keyed on `packetSequence` without issuing an unconditional dummy `context.Upload()` probe or caching `cachedGraphId`
- **AND** `EnvironmentRenderFeature` prepares its reactive shader without scanning foreign payloads' `conservativeRasterVisibility`
- **AND** reactive transparent contributors execute before `TsaaStage::Resolve` so particle color and reactive masks participate accurately in temporal resolve and history rejection.
