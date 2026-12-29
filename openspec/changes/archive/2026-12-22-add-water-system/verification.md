# Water Phase 1 verification

Date: 2026-12-22. Scope: Phase 1 closure for `engine/water/{core,assets,render,adaptor,adaptor/render,editor}` on macOS arm64 (Apple M4, Metal). No engine core/low-level modules (`engine/core`, `engine/framework`, `engine/aurora`, `engine/content`, `engine/sandbox`, `python/`) were modified in this closure pass.

## Build

Used the existing `build/` cache (Ninja Multi-Config, `Debug`, `3RD_PATH=/Users/yiwenxue/program/SkyEngine/build/3rd/MacOS-arm`, `SKY_BUILD_WATER=ON`).

- Built `WaterTest`, `Water.InterfaceTest`, `Water.AssetsTest`, `Water.RenderTest`, `Water.NativeTest`, `Water.WorldTest`, `Water.ModuleTest`, `Water.RenderAdaptorTest`, `Water.EditorTest`, and `EditorShellTest`: passed (existing macOS deployment target `15.8` vs `15.0` and duplicate `-liconv` linker warnings remain).
- Verified isolated `SKY_BUILD_WATER=OFF` configure and build (`WaterTest`, `Water.InterfaceTest`): passed.
- Restored `SKY_BUILD_WATER=ON`, rebuilt `Water.World`, `Water.WorldTest`, `Water.Editor`, `Water.EditorTest`, `Water.Render`, `Water.RenderTest`, and `Water.RenderAdaptorTest`, confirmed `SKY_BUILD_WATER:BOOL=ON` in `build/CMakeCache.txt`, and re-ran the 8 non-GPU water tests: passed.

## Executed checks and tests

| Check | Result | Coverage |
| --- | --- | --- |
| `WaterTest` | Passed (ON and OFF) | Decoupled simulators, `WaterSession` isolation, wave clock sync, `ExportSyncState`/`ApplySyncState`, late disturbance reconstruction, checkpoints |
| `Water.InterfaceTest` | Passed (ON and OFF) | Pure `Water.Interface` contracts without concrete session/Framework/Aurora linkage |
| `Water.AssetsTest` | Passed | `WaterArchive` v3 codecs and `Water.Metadata` reflection registration |
| `Water.RenderTest` | Passed | `WaterPayload` v4, Compute FFT skip on non-ocean frames, TBDR subpass chain, persistent caching, all debug views, retire lifecycle |
| `Water.WorldTest` | Passed | Subsystem lifecycle, reset revocation, typed body components, asset refs, River/Waterfall `modelMatrix` tracking, Ocean/Lake `ITransformEvent` bounds tracking (`OceanAndLakeTransformChangesUpdateConfigRevisionBoundsAndSampling`), surface drifters |
| `Water.ModuleTest` | Passed | Dynamic module loading and cross-DLL service contracts |
| `Water.RenderAdaptorTest` | Passed | `AuroraMesh` (`U16`/`U32`) and `AuroraTexture` flow-map resolution across `LOADING`/`LOADED`/`FAILED` and same-epoch `releasedResources` |
| `Water.EditorTest` | Passed | `View -> Water Debug` action registration, cycling, and non-mutating `WaterDebugViewOverride` |
| `EditorShellTest --gtest_filter="*Water*"` | 4/4 passed | Reflected editing, undo/redo, save/reload, play preview, multi-body Weather+Drifter worlds, subsystem config persistence, Showcase worlds |
| `Water.NativeTest` (host Metal GPU, Apple M4) | 11/11 passed | Cross-backend Slang compile (Vulkan + Metal), optical multi-body rendering, all 11 debug views, animation/orbit, 1440p benchmark (`full_ocean=4.948 ms`, `water_delta=3.205 ms`, `mergedRP=1`, `mergedSub=2`, `memoryless=4`, `savedKB=72000`, `elidedStores=3`), 3-cascade Compute FFT, pixel-by-pixel multi-client sync (`postMismatch=0/65536` for FFT-only, WaveParticle-only, and integrated FFT+WaveParticle), compute soft-meshlet occlusion |
| `python3 python/shader_headers.py --config engine/water/resources.json --check` | Passed | Generated `.slangh` headers match declarations |
| `shader_project.append_program` check (`engine/water/resources.json` × `vulkan`/`metal`/`d3d12`) | Passed (96 requests) | Includes `CSInitSpectrum`, `VSReactive`, `WATER_DEBUG_VIEW`, and `AURORA_TILE_LOCAL_READ × WATER_DEBUG_VIEW` boolean variants |
| `python3 python/tests/test_cmake_source_ownership.py` | 26 tests, OK (1 skipped) | Production source ownership audit |
| `openspec validate add-water-system --strict` | Valid | OpenSpec schema validation |
| `git diff --check` | Passed | No whitespace errors |

## Phase 1 closure changes

- Completed `engine/water/resources.json` offline shader cook inventory (`CSInitSpectrum`, `VSReactive`, `WATER_DEBUG_VIEW` on `WaterDepth.slang`, and `AURORA_TILE_LOCAL_READ × WATER_DEBUG_VIEW` on `WaterSurface.slang`).
- Wired `ITransformEvent`, `EventBinder<ITransformEvent>`, and `HashActorTransform` onto `OceanWaterComponent` and `LakeWaterComponent` (reusing the existing `RiverWaterComponent`/`WaterfallWaterComponent` pattern without altering bounds semantics) and added `OceanAndLakeTransformChangesUpdateConfigRevisionBoundsAndSampling` to `WaterWorldTest.cpp`.
- Synced `docs/features/water-system-design.md`, `openspec/changes/add-water-system/{proposal,design,tasks,specs/water/spec}.md`, and `openspec/capability-map.json` (`requirements: 4`) with the delivered implementation.

## Existing environment limitations & deferred boundaries

- Terminal sandbox blocks `MTLCreateSystemDefaultDevice`; `Water.NativeTest` ran on the host Metal GPU to verify all 10 live GPU tests.
- Windows/DX12/Vulkan live GPU execution remains to be verified on CI / Windows hardware.
- Two pre-existing unrelated assertions in `python/tests/test_shader_project.py` (for `particle` and `weather` request counts) were left untouched.
- Phase 2/3 items remain planned: authorable FFT spectrum settings + CPU/GPU FFT sampling alignment, `Physics` rigid-body buoyancy bridge & wake disturbance emission, `Terrain` bed-height queries, `WaterSessionSyncState` binary codec, fullscreen underwater volume fog/waterline post-process, directional shadow sampling, scene IBL/skybox reflections, configurable SSR tiers, spline/flowmap authoring tools, `Particle`/`Audio` hooks, and 2D shallow-water heightfield simulation.
- No commit, main-spec synchronization, or OpenSpec archive was performed.
