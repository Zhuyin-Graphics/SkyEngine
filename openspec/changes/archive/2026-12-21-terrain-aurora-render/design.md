## Context

`terrain-large-world-core` established the render-agnostic terrain data/streaming foundation and archived decisions D7 (Aurora render layer: feature processor, per-LOD atlases, clipmap instancing, material), D13 (LOD seam stitching: downward skirts by default, optional vertex geomorphing, shared across clipmap rings and tile-LOD adjacency), and D14 (GPU-driven terrain node: CPU residency delta -> GPU compute culling/compaction/indirect draw, with CPU fallback). This change implements those decisions on SkyEngine's production Aurora FrameGraph renderer (`ISceneRenderExtension` / `ISceneRenderExtensionSource`).

## Goals / Non-Goals

**Goals:**

- Keep `engine/terrain` (`Terrain`) and `plugins/terrain/runtime` (`Terrain.Static`) completely free of Aurora/RHI headers while streaming multi-LOD decoded height/splat snapshots to any registered `ITerrainRenderSink`.
- Implement per-LOD persistent GPU heightmap (`R32_SFLOAT`) and splatmap (`RGBA8_UNORM`) `Texture2DArray` atlases with incremental sub-region `BufferImageCopyPass` uploads and free-slot reuse.
- Implement camera-centered snap-to-grid clipmap blocks with 4-side downward skirts (default) and optional diagonal-matched vertex geomorphing.
- Implement both the GPU-driven `FrameComputePass` (`CSResetArgs` + `CSCullBlocks`) -> `DrawIndexedIndirect` path and the CPU-driven `CullBlocksCpu` -> direct instanced `DrawIndexed` fallback path with bit-exact parity.
- Package all terrain shaders via Aurora's shared declaration + `plugin.json` module resource contract (`ShaderHeaders.Check` + `ShaderResources.Stage`).

**Non-Goals:**

- Modifying `TerrainField` LOD0 CPU queries, `TerrainCollisionLayer` physics colliders, or `TerrainGeometryProvider` navigation extraction.
- Editor terrain brush/sculpting UI tooling (owned by `terrain-editor-tools`).
- Foliage/vegetation GPU rendering (owned by `vegetation-aurora-render`).

## Decisions

1. **Render-agnostic sink handoff (`ITerrainRenderSink`)**: `TerrainSystem` stores decoded per-`(coord, lod)` height + RGBA8 splat payloads in an internal map decoupled from `TerrainField` (which stays LOD0-only) and publishes incremental `TerrainRenderSnapshot` deltas (`addedOrUpdated`, `removed`, `resetAll`, `TerrainMeta`, `TerrainMaterialConfig`) via `Interface<ITerrainRenderSink>::Get()`. When no render module is loaded, publishing is a no-op.
2. **Per-LOD `Texture2DArray` atlases with manual bilinear height fetch and budgeted streaming**: Height tiles are uploaded into `PixelFormat::R32_SFLOAT` array layers (one array slice per LOD, default `1024x1024`, auto-expanded to `>= 2048` when `tileSize > 64`) and sampled with manual bilinear `Load()` in `TerrainClipmap.slang`. This avoids hardware `R32_SFLOAT` linear-filter capability gaps across Vulkan/DX12/Metal and guarantees zero cross-slot bleed at tile borders. Splat tiles (`RGBA8_UNORM`) use linear filtering clamped strictly to texel centers (`origin + 0.5 + uv * (cellSize - 1)`). On large worlds (e.g. `2km x 2km`, `32x32 = 1024` tiles across `6` LODs), `TerrainRenderSource::Append` chunks sync packets (`<= maxUploadsPerFrame` tiles and `<= 4 MiB` per packet, coarsest LOD first) and `TerrainRenderFeature::Prepare` drains at most `maxUploadsPerFrame` uploads per frame (`<= 128` copy passes, staying well below Aurora's `MAX_GRAPH_PASSES = 2048` and `16 MiB` extension payload limit), exposing slots in `tileTable` only once uploaded.
3. **Open-addressing GPU tile residency table + dual GPU/CPU culling**: `TerrainAtlasManager` packs uploaded resident `(tx, tz, lod)` atlas slot rectangles and `[minHeight, maxHeight]` bounds into a power-of-two linear-probed hash table (`3 x float4` per entry, `32`-probe lookup) uploaded only when residency changes. On the GPU-driven path (`preferGpuDriven == true`), `CSResetArgs` initializes the 5-uint `DrawIndexedIndirect` buffer and `CSCullBlocks` frustum-culls clipmap candidates (default `6` levels covering `+-2048m` in `304` blocks, with strided coarse-block bounds probing for `> 16`-tile spans) against resident tile vertical bounds while compacting visible `GpuTerrainBlockInstance` entries atomically. When `preferGpuDriven == false` (or compute shaders are unavailable), `TerrainAtlasManager::CullBlocksCpu` executes the identical frustum + residency test on CPU and issues a direct instanced `DrawIndexed` call.
4. **Seam stitching (skirts default + optional geomorphing)**: `BuildTerrainClipmapBlockMesh` appends 4-side downward skirts (`skirtFlag = 1`) displaced by `-skirtDepth` in `VSMain`. Optional geomorphing blends odd vertices near ring outer borders (`[geomorphStart, 1.0]`) toward their bracketing coarse vertices, matching the `i10 <-> i01` quad triangulation diagonal for `(oddX && oddZ)` center vertices.
5. **Module boundary and lifecycle (`Terrain.AuroraRender`)**: `Terrain.AuroraRender` is a dynamic module DLL (`BuiltinRenderFeatureIndex::TERRAIN = 11`) registering `TerrainRenderSource` with both `Interface<ITerrainRenderSink>` and `SceneRenderExtensionSourceRegistry` symmetrically in `Init()` / `Shutdown()`, while `Terrain.Adaptor` remains a clean static library linkable by headless tests and `Terrain.NativeTest`.

## Risks / Trade-offs

- [Atlas capacity growth / fragmentation] -> `TerrainAtlasManager` tracks free slot stacks per LOD and reuses released slots immediately; dynamic atlas reallocation triggers `resetAll` re-upload cleanly.
- [Shader/C++ uniform layout drift] -> Both `TerrainClipmapPass` (`TerrainPass.h`) and `TerrainCullPass` (`TerrainCullPass.h`) use `AURORA_SHADER_PASS`, verified by `ShaderHeaders.Check` and Aurora runtime reflection validation.
- [Headless CI without GPU] -> `Terrain.NativeTest` is tagged `LABELS gpu` so headless CI runs `TerrainTest`, `TerrainPluginTest`, `TerrainAdaptorTest`, `Terrain.ModuleTest`, and `CMakeSourceOwnership`, while GPU hosts also run full Vulkan validation + visual parity checks.
