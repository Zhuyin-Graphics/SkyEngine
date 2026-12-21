## 1. Aurora render adaptor

- [x] 1.1 Create the aurora terrain render adaptor target (`Terrain.Adaptor`) and dynamic module registration (`Terrain.AuroraRender`, `BuiltinRenderFeatureIndex::TERRAIN = 11`, `configs/modules_{editor,game}.json`)
- [x] 1.2 Implement the aurora terrain feature processor (`TerrainRenderFeature` + `TerrainRenderSource` + plain-data `ITerrainRenderSink`) consuming core metadata, incremental `(tile, LOD)` deltas, and decoded height/splat payloads per World
- [x] 1.3 Move clipmap block mesh, per-level layout (`8x8` rings), and snap-to-grid camera tracking into the render layer (`TerrainClipmap`), mapping each ring to a tile LOD
- [x] 1.4 Implement per-LOD GPU heightmap (`R32_SFLOAT`) and splatmap (`RGBA8_UNORM`) `Texture2DArray` atlases (`TerrainAtlasManager`) with incremental sub-region upload on tile-LOD load and free-slot release/reuse on unload
- [x] 1.5 Implement instanced clipmap block rendering sampling each ring's LOD atlas through Aurora FrameGraph (`ISceneRenderExtension`, `GetOrder() = 20u`, `LoadOp::LOAD`, reverse-depth compatible)

## 2. Stitching and material

- [x] 2.1 Implement skirt-based LOD seam stitching (`4`-side downward skirts, enabled by default) along clipmap block edges
- [x] 2.2 Implement optional vertex geomorphing between adjacent LOD levels matching the coarse quad triangulation diagonal
- [x] 2.3 Apply the same skirt/geomorph stitching and cross-LOD fallback tile lookup to adjacent tiles rendered at different LODs
- [x] 2.4 Verify stitching and multi-LOD render snapshot retention do not affect core `TerrainField` LOD0 data, CPU queries, physics collision, or navigation extraction
- [x] 2.5 Bind terrain material parameters (`TerrainMaterialConfig`, height scale/offset, 4-layer colors/roughness, splatmap sampling, height fog) and shader entry points (`VSMain`, `FSMain`, `FSDepth`)
- [x] 2.6 Package shared shader declarations (`TerrainPass.h` / `TerrainCullPass.h` -> `.slangh`) and Slang programs (`TerrainClipmap.slang`, `TerrainCull.slang`) via `plugins/terrain/plugin.json` and root `ShaderResources.Stage`

## 3. GPU-driven path

- [x] 3.1 Implement the open-addressing GPU resident tile hash table and per-LOD atlas slot table with incremental updates from `TerrainSystem`'s residency delta
- [x] 3.2 Implement GPU compute block/tile frustum culling and LOD/ring residency lookup (`TerrainCull.slang`: `CSCullBlocks`)
- [x] 3.3 Implement atomic instance compaction and `DrawIndexedIndirect` argument generation (`CSResetArgs` + `CSCullBlocks`)
- [x] 3.4 Implement the GPU-driven `DrawIndexedIndirect` raster pass sampling the selected LOD atlas
- [x] 3.5 Retain and validate the CPU-driven fallback path (`CullBlocksCpu` + direct instanced `DrawIndexed`) against the GPU-driven path (verified 100.00% bit-exact pixel parity on Vulkan RTX 3080)

## 4. Validation

- [x] 4.1 Add headless CPU unit tests (`TerrainAdaptorTest`, including budgeted coarsest-first uploads and chunked sync), dynamic module load/unload lifecycle test (`Terrain.ModuleTest`), and Vulkan GPU demo tests (`Terrain.NativeTest`, `LABELS gpu`, covering 256m Forward-Z parity + 2km x 2km 1,024-tile 6-LOD Reverse-Z streaming & performance)
- [x] 4.2 Build all terrain/aurora targets and confirm `ShaderHeaders.Check`, `CMakeSourceOwnership`, `TerrainTest`, `TerrainPluginTest`, `TerrainAdaptorTest`, `Terrain.ModuleTest`, and `Terrain.NativeTest` pass cleanly with zero Vulkan validation errors
