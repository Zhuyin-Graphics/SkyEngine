# Water Phase 2B verification

Date: 2026-12-23. Scope: Phase 2B (`add-water-physics-terrain-integration`) across `engine/water/{core,assets,adaptor}`, `plugins/terrain/water`, and `plugins/jolt/water` on macOS arm64 (Apple M4, Metal). No engine core/low-level modules (`engine/core`, `engine/framework`, `engine/aurora`, `engine/content`, `engine/sandbox`, `engine/physics`, `engine/terrain`, `python/`) were modified.

## Build

Used the existing `build/` cache (Ninja Multi-Config, `Debug`, `3RD_PATH=/Users/yiwenxue/program/SkyEngine/build/3rd/MacOS-arm`, `SKY_BUILD_WATER=ON`).

- Built `WaterTest`, `Water.InterfaceTest`, `Water.AssetsTest`, `Water.RenderTest`, `Water.NativeTest`, `Water.WorldTest`, `Water.ModuleTest`, `Water.RenderAdaptorTest`, `Water.EditorTest`, `EditorShellTest`, `TerrainWaterTest`, `JoltWaterTest`, `JoltPhysicsTest`, and `TerrainPhysicsTest`: passed.
- Verified isolated `SKY_BUILD_WATER=OFF` configure, build (`WaterTest`, `Water.InterfaceTest`, `TerrainWaterTest`), and tests: `3/3` passed.
- Restored `SKY_BUILD_WATER=ON`, rebuilt `Water.World`, `Water.WorldTest`, `Water.Editor`, `Water.EditorTest`, `Water.Render`, `Water.RenderTest`, `Water.RenderAdaptorTest`, and `JoltWaterTest`, confirmed `SKY_BUILD_WATER:BOOL=ON` in `build/CMakeCache.txt`, and re-ran all 10 non-GPU water tests: `10/10` passed.

## Executed checks and tests

| Check | Result | Coverage |
| --- | --- | --- |
| `WaterTest` | Passed (ON and OFF) | Includes `BedHeightProviderPropagatesToPublishedSnapshots` |
| `Water.InterfaceTest` | Passed (ON and OFF) | Includes `BuoyancyDetailedWakeEmitterAndBedHeightProviderContracts` (force conservation under `maxAcceleration` clamp, wake thresholds/splash/cooldown/clamp, dry land, waterfall exemption, shallow `EvaluateWaterSubmersion` clamp) |
| `Water.AssetsTest` | Passed | Includes `WaterWakeSettings` metadata registration check |
| `Water.RenderTest` | Passed | `WaterPayload` v5, FFT skip fallback, TBDR subpass chain |
| `Water.WorldTest` | Passed | Includes `BuoyancyComponentPhysicsStepBridgeAndBedProviderLifecycle` (reflection, `PersistentDataType`, fake `IPhysicsSystem` step bridge, wake disturbance enqueue, `SetBedHeightProvider` surviving `World::Reset()`) |
| `Water.ModuleTest` | Passed | Dynamic module loading and cross-DLL service contracts |
| `Water.RenderAdaptorTest` | Passed | `AuroraMesh`/`AuroraTexture` resolution and same-epoch `releasedResources` |
| `Water.EditorTest` | Passed | `View -> Water Debug` action registration and cycling |
| `TerrainWaterTest` | Passed (ON and OFF) | Real `TerrainSystem` sloped beach tile: submerged depth override (`≈6.5 m`), dry island (`waterDepth=0`, `insideWaterBody=false`), out-of-tile authored fallback (`40 m`), safe `Detach()` after `TerrainSystem` destruction |
| `JoltWaterTest` | Passed | Real Jolt `PhysicsSystem` + `WaterSystem` + `JoltWaterBodyResolver` auto-binding: dynamic 100 kg crate floats near equilibrium (`-2.5 < y < 1.5`), drags horizontal velocity (`vx < 2.5`), emits wake disturbances (`emittedCount > 0`), and produces measurable wave height changes using default `WaterWakeSettings` |
| `EditorShellTest --gtest_filter="*Water*"` | 4/4 passed | Reflected editing, undo/redo, save/reload, play preview, multi-body & Showcase worlds |
| `TerrainPhysicsTest` | 2/2 passed | No regression in Terrain-Physics bridge |
| `JoltPhysicsTest` | 81/81 passed (5 disabled) | No regression in Jolt backend & step listeners |
| `Water.NativeTest` (host Metal GPU, Apple M4) | 12/12 passed | Cross-backend Slang compile, optical water & debug views, 1440p benchmark (`full_ocean=5.583 ms`, `water_delta=3.537 ms`, `mergedRP=1`, `mergedSub=2`, `memoryless=4`, `savedKB=72000`, `elidedStores=3`), multi-client sync (`postMismatch=0/65536`), CPU/GPU FFT parity (`err=0.0147..0.1594 m`) |
| `python3 python/shader_headers.py --config engine/water/resources.json --check` | Passed | Generated `.slangh` headers match declarations |
| `python3 python/tests/test_cmake_source_ownership.py` | 26 tests, OK (1 skipped) | Production source ownership audit (including `TerrainWater` and `JoltWater`) |
| Coding rules scan (`engine/water/`, `plugins/terrain/water/`, `plugins/jolt/water/`) | Passed | Zero `throw`/`try`/`catch`/`dynamic_cast` violations |

## Key bug caught and fixed during verification

- `JoltWaterTest` initially exhibited a self-propulsion feedback loop (`y=+1.999`, `vx=+5.592`, 16 stacked wake rings). Root cause: `WaveParticleField::SampleWave` computed horizontal `orbitalVelocity` from `wp.dispersionSpeed * envelope * 0.5f` independent of `wp.amplitude`, producing a `1.75 m/s` radial jet even for tiny ripples, while `WaterWakeSettings` defaults overlapped too many rings behind a moving body.
- Fix: scaled `WaveParticleField` orbital velocity by `std::clamp(pulse / wp.radius, -1.f, 1.f)` and tuned `WaterWakeSettings` defaults (`emitIntervalSeconds=0.25`, `amplitudeScale=0.04`, `maxAmplitude=0.35`, `baseRadius=0.8`, `dispersionSpeed=4.0`, `lifetimeSeconds=2.5`). Verified cleanly by `JoltWaterTest` and full suite re-run.

## Deferred boundaries

- No commit or OpenSpec archive was performed for Phase 2A (`add-water-fft-config-and-sync-codec`) or Phase 2B (`add-water-physics-terrain-integration`) pending user confirmation.
- Windows/DX12/Vulkan live GPU execution remains to be verified on CI / Windows hardware.
- Phase 2C rendering polish (fullscreen underwater fog/waterline post-process, directional shadow sampling, scene IBL/skybox reflections, configurable SSR tiers) remains planned.
