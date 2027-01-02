# Design: Aurora Feeder Revision Stability, Shader Index Cache Invalidation, and Water Variant/DXIL Cook Closure

## Context

This change bundles three focused bug fixes across `Aurora.Adaptor.Static`, `Aurora.Core.Static`, `Water`, and `AssetTool`:

1. **`AssetResourceFeeder` / `RenderSceneBridge` revision contract**:
   - `AssetResourceFeeder::Impl::Revision()` is defined as the sum of six monotonic counters: `sourceRevision + manualSerial + watchedSerial + asyncCompletionSerial + AssetManager::GetProductChangeSerial() + CurrentRigSerial()`.
   - Every invalidation event (`Invalidate`, `AssetWatch`, `AssetManager` product change, async bulk/shader completion, `ISkeletalRigSource` serial change, or `rigSource` provider swap) already increments one of those counters *before* `RenderSceneBridge::Sync` snapshots `const uint64_t sourceRevision = resources->Revision()`.
   - Incrementing `sourceRevision` a second time inside `ResolveGeometryLocked` / `ResolveSkeletalLocked` (lines 606, 678, 697, 774 of `SceneMeshConversion.cpp`) violates read/consume idempotence: the consumer itself mutates the revision it is currently syncing to, guaranteeing a phantom Frame N+1 full sync on every reload.
   - Multi-bridge safety is preserved without those increments because every `RenderSceneBridge` tracks its own `lastSyncedResourceRevision` and independently compares against the upstream serial sum.

2. **`ShaderCacheService` deterministic index invalidation**:
   - `ShaderCacheService::GetOrLoadProductIndex(root, target)` keys `mProductIndices` by `RootIdentity(root) + "|" + ShaderTargetDirName(target)` and validates cached entries with `(fileSize, mtimeTick)`.
   - Same-size atomic rewrites inside one Windows NTFS clock quantum (~15.625 ms) produce identical `(fileSize, mtimeTick)` tuples, causing stale index hits and potentially stale `mProductMap` hits.
   - Adding `void ShaderCacheService::InvalidateProductIndex(const sky::IFileSystem &root, uint32_t target)` removes both the exact `(root, target)` index entry from `mProductIndices` and every product-memory entry in `mProductLru`/`mProductMap` matching `(RootIdentity(root), target)` while decrementing `mProductBytes` accurately.
   - Calling `InvalidateProductIndex` immediately after `WriteFileAtomic` succeeds inside `UpsertLocalArtifact` (`ShaderCacheStore.cpp`, covering all `ShaderResolver` write paths and direct callers) and `ShaderCacheWriter::ApplyBatch` (`ShaderCacheWriter.cpp`) eliminates all dependence on filesystem timestamp resolution for in-process writes while keeping other roots and other targets warm.

3. **3-layer `WaterSurface.slang` variant domain & DXIL cook alignment**:
   - **Layer 1 (`WaterSurface.slang.json`)**: `AURORA_TILE_LOCAL_READ` is a global pipeline switch declared in `aurora/config/pipeline_variants.json` (`domain: PIPELINE`, `bool`, `width: 1`, `default: false`). Declaring `"domain": "pipeline"` in `WaterSurface.slang.json` makes `MergeVariantSchemas(waterSchema, &pipelineLayout.schema)` succeed instead of tripping the domain-conflict sentinel (`totalBits = UINT32_MAX`).
   - **Layer 2 (`ShaderTechnique.cpp`)**: Standalone contributors (`WaterRenderFeature`, `WaterAnomalyNativeTest`, `WaterPreExposureBlindTest`) call `CompileShaderTechnique(resources, backend, technique)` with `resolved == nullptr` and pass `technique.variant` containing both `PIPELINE`-domain (`AURORA_TILE_LOCAL_READ`) and `SHADER`-domain (`WATER_DEBUG_VIEW`) entries. Splitting `technique.variant.entries` by `entry->domain` against `programSchema` routes `PIPELINE` entries to `pipelineValues` and `SHADER` entries to `shaderValues`, rejects unknown keys and `VERTEX`-domain keys explicitly with `RendererErrorCode::INVALID_ARGUMENT`, and delegates validation and defaulting to `ResolveShaderVariant`. In `PRODUCTS` mode, `ResolveSchema` loads the cooked merged schema (which includes `AURORA_TILE_DEPTH_LOCAL_READ` with default `false`) from `index.bin`, so omitted pipeline keys default cleanly and match `FindPublishedSelection` with exact `schemaFp` parity.
   - **Layer 3 (`ShaderUsageEmitter.cpp`)**: DXIL forbids `SubpassInput` (`SlangReflectionExtractor.cpp:385, 605`) and DX12 never enables tile local read. Skipping variant entries where `targetEnum == ShaderTarget::DXIL` and either `AURORA_TILE_LOCAL_READ` or `AURORA_TILE_DEPTH_LOCAL_READ` has a non-zero value in both `AppendProgramJson` and `EmitMaterialUsage` ensures `AssetTool --emit-shader-usage` emits all 4 `WaterSurface.slang` variants for `SPIRV`/`MSL` and only the 2 valid `AURORA_TILE_LOCAL_READ=false` variants for `DXIL`.

## Goals / Non-Goals

- **Goals**:
  - Zero phantom Frame N+1 full syncs after resource invalidations; `EditorHostPickingTest` 4/4 GPU pass.
  - Zero mtime-granularity races after in-process `index.bin` publications; `ShaderResolverTest` deterministic on Windows.
  - Clean `WaterSurface.slang` cooking and runtime `DEVELOPMENT`/`PRODUCTS` resolution across `SPIRV`, `MSL`, and `DXIL`, plus green `test_v3_end_to_end_pipeline.py` and `test_shader_project.py`.
- **Non-Goals**:
  - Do not alter `RenderSceneBridge::Sync` full-sync vs incremental-sync semantics or `EditorSceneGeometryTracker` generation logic.
  - Do not change on-disk `ShaderCacheIndex` format (`kFormatVersion = 12`) or `ShaderVariantSchema` hashing rules.
  - Do not remove `AURORA_TILE_LOCAL_READ` variants from `engine/water/resources.json` (Vulkan and Metal TBDR require them).

## Risks / Trade-offs

- **External cross-process `index.bin` edits within one NTFS tick**: `InvalidateProductIndex` solves all in-process publications (all unit tests, `ShaderCookTool`, `Editor`, runtime); cross-process concurrent writers are already serialized via `ScopedCacheLock` and out-of-process tools do not share RAM caches.
- **Standalone `CompileShaderTechnique` with `VERTEX`-domain keys**: Explicitly rejecting `VERTEX`-domain keys when `resolved == nullptr` preserves existing strictness (vertex switches must come from resolved mesh `VertexSemanticMask`).
