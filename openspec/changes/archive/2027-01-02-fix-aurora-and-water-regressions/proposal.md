# Change: Fix Aurora Feeder Revision Loop, Shader Index Cache Staleness, and Water Variant/DXIL Cook Regressions

## Why

Three pre-existing regressions on `main` cause deterministic GPU picking failures, intermittent Windows CI flakes, and end-to-end shader cook failures:

1. **Phantom Frame N+1 Full Sync breaking `EditorHostPickingTest` (4/4 GPU failures)**: `AssetResourceFeeder::Impl::ResolveGeometryLocked` and `ResolveSkeletalLocked` increment `sourceRevision` while consuming dirty cache entries that were already accounted for by upstream serials (`manualSerial`, `watchedSerial`, `asyncCompletionSerial`, `AssetManager::GetProductChangeSerial()`, `CurrentRigSerial()`). Because `RenderSceneBridge::Sync` records the pre-sync revision, Frame N+1 observes a spurious revision mismatch, triggers a phantom full sync, bumps `EditorSceneGeometryTracker`'s generation, and cancels active viewport picks.
2. **Windows NTFS mtime-granularity flake in `ShaderResolverTest.DownstreamProducerChangesOnlyInvalidateTheirTarget`**: `ShaderCacheService::GetOrLoadProductIndex` caches parsed `index.bin` lookups keyed only by `(file_size, last_write_time)`. When `UpsertLocalArtifact` or `ShaderCacheWriter::ApplyBatch` rewrites `<target>/index.bin` with the same byte size inside a single 15.625 ms Windows NTFS clock tick (e.g., replacing an `artifactId` in-place), subsequent `PRODUCTS` lookups serve stale index or product-memory entries.
3. **`WaterSurface.slang` variant-domain collision & DXIL `SubpassInput` cook failure**:
   - `engine/water/assets/shaders/water/WaterSurface.slang.json` declares `AURORA_TILE_LOCAL_READ` without `"domain": "pipeline"`, colliding with `aurora/config/pipeline_variants.json` during `MergeVariantSchemas` (`totalBits = UINT32_MAX`).
   - `CompileShaderTechnique` with `resolved == nullptr` routes all `technique.variant` entries into the `SHADER` domain, rejecting `PIPELINE`-domain keys like `AURORA_TILE_LOCAL_READ`.
   - `tools/asset_tool/ShaderUsageEmitter.cpp` emits `AURORA_TILE_LOCAL_READ=true` requests for `ShaderTarget::DXIL`, which `SlangReflectionExtractor` forbids (`SubpassInput` is unsupported on DXIL).

## What Changes

- **Feeder Revision Stability**: Remove the 4 redundant `sourceRevision.fetch_add(1u)` calls inside `AssetResourceFeeder::Impl::ResolveSkeletalLocked` and `ResolveGeometryLocked` (`engine/aurora/adaptor/src/renderer/SceneMeshConversion.cpp`) so consuming or failing dirty cache entries never fabricates a second revision bump.
- **Explicit Shader Index & Product Memory Invalidation**: Add `ShaderCacheService::InvalidateProductIndex(const sky::IFileSystem &root, uint32_t target)` (evicting `mProductIndices` and target-scoped `mProductLru`/`mProductMap` entries) and call it immediately after every successful `WriteFileAtomic` of `<target>/index.bin` in `UpsertLocalArtifact` and `ShaderCacheWriter::ApplyBatch`.
- **3-Layer Water Variant Domain & DXIL Cook Closure**:
  - Mark `AURORA_TILE_LOCAL_READ` with `"domain": "pipeline"` in `engine/water/assets/shaders/water/WaterSurface.slang.json`.
  - Update `CompileShaderTechniqueImpl` (`resolved == nullptr`) in `engine/aurora/core/src/aurora/shader/ShaderTechnique.cpp` to split `technique.variant` by declared `ShaderVariantDomain` (`PIPELINE` vs `SHADER`, rejecting unknown or `VERTEX`-domain keys explicitly) while preserving `PRODUCTS` mode schema fingerprint parity.
  - Filter out `AURORA_TILE_LOCAL_READ != 0` and `AURORA_TILE_DEPTH_LOCAL_READ != 0` variant combinations for `ShaderTarget::DXIL` in `tools/asset_tool/ShaderUsageEmitter.cpp` while retaining full tile-local-read coverage for `SPIRV` and `MSL`.

## Impact

- Affected specs: `aurora-renderer`, `water`.
- Affected code:
  - `engine/aurora/adaptor/src/renderer/SceneMeshConversion.cpp`
  - `engine/aurora/core/include/aurora/shader/ShaderCacheService.h`
  - `engine/aurora/core/src/aurora/shader/ShaderCacheService.cpp`
  - `engine/aurora/core/src/aurora/shader/ShaderCacheStore.cpp`
  - `engine/aurora/core/src/aurora/shader/ShaderCacheWriter.cpp`
  - `engine/aurora/core/src/aurora/shader/ShaderTechnique.cpp`
  - `engine/water/assets/shaders/water/WaterSurface.slang.json`
  - `tools/asset_tool/ShaderUsageEmitter.cpp`
- Zero new third-party dependencies, zero architecture or module-boundary changes, zero exception or `dynamic_cast` introductions.
