# Proposal: Phase 4B — 4-Set Binding Layout, SceneMedium Relocation, and Multi-Stage External Contributors

## Problem Statement

After Phase 4A rebuilt `SceneRenderFeature` into the 11-stage `SceneRenderPipeline` + `SceneBlackboard` + `IRenderStageContributor`, three structural debts remain in the scene shading and contributor layer:

1. **4-Set Binding Pollution and Mobile Vulkan Texture Limit Violation**:
   - `SceneLightingPass`, `SceneEnvironmentPass`, and `SceneGiPass` occupy Set 1 slots `1..28`, turning Set 1 into a global collision space and pushing `TransparentPass` to slots `29..31`.
   - `SceneGiPass` exposes 6 GI-producer-only bindings (`gGiNodes`, `gGiTriangles`, `gGiRays`, `gGiInstances`, `gVctSource`, `gVctTransforms`) and 7 separate VCT mip textures (`gVct0..gVct6`) into every lit material shader. As a result, `LitPbr.slang` declares **19** active sampled images, exceeding Android Vulkan 1.1's guaranteed `maxPerStageDescriptorSampledImages = 16` minimum.
   - Dead `ScenePass.h` / `ScenePass.slangh` still exists in shader exports.
   - `Transparent.slang` and `Water.slang` include `OpaquePass.slangh` instead of `TransparentPass.slangh`, forcing a `slot0->name == gOpaquePass` fallback hack in `DrawBindingContext`.
   - `Motion.slang` lacks previous-frame instance transforms (`gPreviousInstanceTransforms`), causing `SceneTsaaRenderer` to reject motion whenever an instanced batch updates its revision.

2. **`SceneMedium` Coupling in `Aurora.Core`**:
   - `SceneMedium.{h,cpp}` and `SceneMediumLayout.h` still reside in `engine/aurora/core`, forcing `Aurora.Renderer.Interface` (`IRenderFeature.h` / `IRenderStageContributor.h`) to couple directly to atmosphere/cloud/fog domain data.

3. **Legacy Single-Stage External Contributors & Import Caching Hacks**:
   - `TerrainRenderFeature`, `VegetationRenderFeature`, `EnvironmentRenderFeature`, and `ParticleRenderFeature` still implement only single-stage `ISceneRenderExtension::Build()`.
   - Terrain and Vegetation compile dead `depthShader` (`FSDepth`) without casting CSM shadows, run post-opaque instead of in `PRE_VIEW_COMPUTE` / `SHADOW` / `OPAQUE`, serialize snapshots to binary blobs (`TRN1` / `VEG1`) on the live main-thread path, and cache `importedGraphId` manually.
   - `GpuParticleSimulator` issues an unconditional dummy `context.Upload()` every frame purely to probe `currentGraphId` for manual `cachedGraphId` tracking, and `MeshRendererBackend` caches `cachedGraphId` manually instead of using idempotent `ImportBuffer` + commit-time initialization.
   - `engine/templates/game/configs/modules_game.json` is missing Terrain and Vegetation render modules.

## Proposed Solution

1. **4-Set Redesign & VCT Atlas Compaction**:
   - Delete dead `ScenePass.h` / `ScenePass.slangh`.
   - Move view-invariant read-only `SceneLightingPass` (`0:2..6`), `SceneEnvironmentPass` (`0:7..14`), and consumer `SceneGiPass` (`0:15..19`) into **Set 0** alongside `GlobalBlock` (`0:0..1`).
   - Collapse `gVct0..gVct6` into a single packed 2D radiance atlas `gGiVctVolume` populated by a single hazard-free `FSPack` pass, bringing `LitPbr.slang` down from **19 to 13** sampled images (`<= 16` Android Vulkan 1.1 budget).
   - Extract GI/VCT producer-only resources into `SceneGiTracePass.h` in independent **Set 1** (`1:0..5`).
   - Rebase `TransparentPass.h` cleanly to independent **Set 1** (`1:0..3`), migrate `Transparent.slang` and `Water.slang` to `TransparentPass.slangh` (parameterizing `ShadowSampling.slang` and shared lit shading), and remove the `OpaquePass` fallback hack from `DrawBindingContext`.
   - Add Set 3 `PreviousInstanceBatch.h` (`3:6 gPreviousInstanceTransforms`) and wire previous-frame instance transforms in `Motion.slang` and `SceneTsaaRenderer`.

2. **Relocate `SceneMedium` from `Core` to `Pipeline`**:
   - Move `SceneMedium.{h,cpp}` and `SceneMediumLayout.h` into `engine/aurora/pipeline`, removing `SceneMedium` coupling from `IRenderFeature.h` and `IRenderStageContributor.h`.
   - Introduce zero-RTTI `ISceneRenderExtension::QueryExtensionInterface` + `ISceneMediumProvider` in `Pipeline`, and publish medium data/lighting/quality on `SceneBlackboard` (with `Weather.Render.Static` linking `Aurora.Pipeline.Static`).

3. **Migrate Terrain, Vegetation, Weather, and Particle to `IRenderStageContributor`**:
   - Implement multi-stage `IRenderStageContributor` (`PRE_VIEW_COMPUTE`, `SHADOW`, `OPAQUE`, `SKY_AND_MEDIUM`, `TRANSPARENT`), preserving pre-resolve reactive ordering for TSAA + Weather + Particle.
   - Enable Terrain and Vegetation CSM shadow casting via their existing `FSDepth` shaders and blackboard shadow cascade descriptors.
   - Adopt zero-copy `ISceneExtensionSnapshot` on live render-source paths while preserving binary wire fallback for existing wire tests.
   - Remove all `cachedGraphId` / `importedGraphId` hacks and `GpuParticleSimulator`'s dummy `context.Upload()` probe using idempotent `ImportBuffer` / `ImportPersistentImage` and `OnFrameCommitted` / `OnFrameDiscarded` initialization tracking.
   - Add Terrain and Vegetation modules to `engine/templates/game/configs/modules_game.json`.

## Scope & Out-of-Scope

- **In Scope**: 4-Set shader/binding cleanup, VCT compaction, `SceneMedium` relocation to `Pipeline`, multi-stage migration of Terrain/Vegetation/Weather/Particle, `modules_game.json` template sync, full CPU & GPU regression verification.
- **Out of Scope**: Thinning `Aurora.Adaptor` / `RenderContributorRegistry` / moving `UiRenderFeature` & Picking to `EditorRender` (Phase 4C), and `VK_EXT_descriptor_heap` / `BindlessHandle` / `UnifiedGeometryPool` (Phase 5).
