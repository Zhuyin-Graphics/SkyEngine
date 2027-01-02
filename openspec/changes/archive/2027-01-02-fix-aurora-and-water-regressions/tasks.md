## 1. Blind Test Authoring (Role-Isolated, Outside Workspace)

- [x] 1.1 Write high-density blind C++ tests covering Fix 1 (`AssetResourceFeeder` / `RenderSceneBridge` single-full-sync revision stability across dirty consumption, reload failure erasure, skeletal reload, and multi-bridge sharing), Fix 2 (`ShaderCacheService::InvalidateProductIndex` target/root isolation, `mProductBytes` accounting, out-of-range target guard, same-size same-tick `index.bin` rewrite visibility via `UpsertLocalArtifact` and `ShaderCacheWriter`, and multi-threaded concurrent safety), and Fix 3 (`WaterSurface.slang.json` `MergeVariantSchemas` with `pipeline_variants.json`, `CompileShaderTechnique` `resolved == nullptr` domain splitting across `DEVELOPMENT` and `PRODUCTS` modes plus invalid/unknown/`VERTEX`-domain rejection)
- [x] 1.2 Write high-density blind Python/CLI tests covering Fix 3 Layer 3 (`AssetTool --emit-shader-usage` DXIL filtering of `AURORA_TILE_LOCAL_READ=true` / `AURORA_TILE_DEPTH_LOCAL_READ=true` for both `resources.json` programs and materials while preserving `vulkan`/`metal` coverage, plus end-to-end `WaterSurface.slang` cooking with `ShaderCookTool` and `pipeline_variants.json`)

## 2. Production Implementation (Blind Implementer, Spec-Only)

- [x] 2.1 Remove the 4 redundant `sourceRevision.fetch_add(1u)` increments from `AssetResourceFeeder::Impl::ResolveSkeletalLocked` and `ResolveGeometryLocked` in `engine/aurora/adaptor/src/renderer/SceneMeshConversion.cpp`
- [x] 2.2 Add `ShaderCacheService::InvalidateProductIndex(const sky::IFileSystem &root, uint32_t target)` in `ShaderCacheService.h`/`.cpp` and invoke it after atomic `index.bin` writes in `UpsertLocalArtifact` (`ShaderCacheStore.cpp`) and `ShaderCacheWriter::ApplyBatch` (`ShaderCacheWriter.cpp`)
- [x] 2.3 Mark `AURORA_TILE_LOCAL_READ` with `"domain":"pipeline"` in `engine/water/assets/shaders/water/WaterSurface.slang.json`, implement domain-aware `technique.variant` splitting for `resolved == nullptr` in `engine/aurora/core/src/aurora/shader/ShaderTechnique.cpp`, and filter non-zero `AURORA_TILE_LOCAL_READ` / `AURORA_TILE_DEPTH_LOCAL_READ` variants for `ShaderTarget::DXIL` in `tools/asset_tool/ShaderUsageEmitter.cpp`

## 3. Verification, Integration & Review

- [x] 3.1 Run Red -> Green verification against all blind C++ and Python tests (isolating blind test source outside workspace during any fix cycle)
- [x] 3.2 Integrate regression tests into `Aurora.CoreTest`, `Aurora.AdaptorTest`, `Water.RenderTest`, and `python/tests/test_shader_project.py`
- [x] 3.3 Build and pass `Aurora.CoreTest`, `Aurora.AdaptorTest`, `Water.RenderTest*`, `EditorHostPickingTest` (4/4 GPU PASS), `Water.NativeTest`, `AssetTool`, `ShaderCookTool`, `test_shader_project.py`, and `test_v3_end_to_end_pipeline.py`
- [x] 3.4 Run `openspec validate --all --strict`, independent diff review, and await user confirmation before `openspec archive` and `git commit`
