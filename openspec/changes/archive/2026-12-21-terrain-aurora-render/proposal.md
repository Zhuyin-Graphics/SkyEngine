## Why

`terrain-large-world-core` delivered the render-agnostic terrain core (tiled data, LOD chains, streaming, collision, procedural generation, component). Its Aurora render layer was split out to integrate with SkyEngine's production Aurora FrameGraph renderer (`ISceneRenderExtension` / `ISceneRenderExtensionSource`) and GPU-driven compute/indirect pipeline.

## What Changes

- Add render-agnostic plain-data handoff (`engine/terrain/include/terrain/TerrainRenderSink.h`: `TerrainMaterialConfig`, `TerrainRenderTileLodData`, `TerrainRenderSnapshot`, `ITerrainRenderSink`) and multi-LOD decoded height/splat retention + incremental snapshot publishing in `TerrainSystem` (`plugins/terrain/runtime`) without introducing any Aurora or GPU dependency into `Terrain` or `Terrain.Static`, and without affecting LOD0 CPU queries, physics, or navigation.
- Implement the Aurora terrain render adaptor (`plugins/terrain/adaptor`: `Terrain.Adaptor`) and dynamic runtime/editor module (`Terrain.AuroraRender`, registered in `configs/modules_editor.json` and `configs/modules_game.json` under `SKY_BUILD_TERRAIN`, using `BuiltinRenderFeatureIndex::TERRAIN = 11`):
  - `TerrainClipmap`: camera-centered snap-to-grid nested `8x8` clipmap rings (`64 + 48*(L-1)` candidate blocks), unit block mesh with 4-side downward skirts (default ON) and optional vertex geomorphing along the coarse quad diagonal.
  - `TerrainAtlasManager`: per-LOD persistent `Texture2DArray` heightmap (`R32_SFLOAT`, manual bilinear `Load()`) and splatmap (`RGBA8_UNORM`, texel-center linear sampling) atlas slot allocator with incremental sub-region uploads, free-slot reuse, open-addressing GPU tile lookup table, and CPU frustum culling fallback.
  - `TerrainRenderFeature` (`aurora::ISceneRenderExtension`, `GetOrder() = 20u`, `SupportsReverseDepth() = true`, `SceneTemporalResponse::STABLE`) and `TerrainRenderSource` (`aurora::ISceneRenderExtensionSource` + `ITerrainRenderSink`): GPU-driven `FrameComputePass` (`CSResetArgs` + `CSCullBlocks`) -> `DrawIndexedIndirect` path AND CPU-driven `CullBlocksCpu` -> direct instanced `DrawIndexed` fallback path, with 4-layer splatmap lighting, isotropic 2D Simplex micro-detail, and scene height fog.
- Package shared shader declarations and Slang programs in `plugins/terrain/plugin.json` (`owner: "terrain"`): `TerrainPass.h` -> `TerrainPass.slangh`, `TerrainCullPass.h` -> `TerrainCullPass.slangh`, `TerrainClipmap.slang` (`VSMain`, `FSMain`, `FSDepth`), and `TerrainCull.slang` (`CSResetArgs`, `CSCullBlocks`), wired into root `ShaderResources.Stage`.
- Add headless unit tests (`TerrainAdaptorTest`), dynamic module lifecycle tests (`Terrain.ModuleTest`), and a real Vulkan GPU demo test (`Terrain.NativeTest`, `LABELS gpu`) verifying GPU-driven vs CPU-fallback pixel parity, upstream scene extension composition, and incremental dirty tile atlas refresh.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `terrain`: aurora render layer for terrain (render-agnostic handoff, feature processor, per-LOD GPU atlases, clipmap LOD geometry, skirt + geomorph stitching, Slang shader packaging, GPU-driven compute cull + indirect draw path, and CPU fallback).

## Impact

- `engine/terrain`: adds plain-data `TerrainRenderSink.h` and default `ITerrainSystem::GetLoadedTileLodData` (zero Aurora dependency).
- `engine/aurora/adaptor`: adds `BuiltinRenderFeatureIndex::TERRAIN = 11`.
- `plugins/terrain`: updates `Terrain.Static` (`TerrainSystem`), `Terrain.Adaptor`, `plugin.json`, adds `Terrain.AuroraRender`, shared shader declarations/Slang programs, and CPU/module/GPU tests.
- `CMakeLists.txt`, `configs/modules_editor.json`, `configs/modules_game.json`: wires `Terrain.AuroraRender` and `ShaderResources.Stage` consumers.
- No new third-party dependencies.
