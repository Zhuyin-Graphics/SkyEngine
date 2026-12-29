# Water Phase 2A verification

Date: 2026-12-23. Scope: Phase 2A (`add-water-fft-config-and-sync-codec`) for `engine/water/{core,assets,render}` on macOS arm64 (Apple M4, Metal). No engine core/low-level modules (`engine/core`, `engine/framework`, `engine/aurora`, `engine/content`, `engine/sandbox`, `python/`) were modified.

## Build

Used the existing `build/` cache (Ninja Multi-Config, `Debug`, `3RD_PATH=/Users/yiwenxue/program/SkyEngine/build/3rd/MacOS-arm`, `SKY_BUILD_WATER=ON`).

- Built `WaterTest`, `Water.InterfaceTest`, `Water.AssetsTest`, `Water.RenderTest`, `Water.NativeTest`, `Water.WorldTest`, `Water.ModuleTest`, `Water.RenderAdaptorTest`, `Water.EditorTest`, and `EditorShellTest`: passed (existing macOS deployment target `15.8` vs `15.0` and duplicate `-liconv` linker warnings remain).
- Verified isolated `SKY_BUILD_WATER=OFF` configure, build (`WaterTest`, `Water.InterfaceTest`), and tests: `2/2` passed.
- Restored `SKY_BUILD_WATER=ON`, rebuilt `Water.World`, `Water.WorldTest`, `Water.Editor`, `Water.EditorTest`, `Water.Render`, `Water.RenderTest`, and `Water.RenderAdaptorTest`, confirmed `SKY_BUILD_WATER:BOOL=ON` in `build/CMakeCache.txt`, and re-ran all 8 non-GPU water tests: `8/8` passed.

## Executed checks and tests

| Check | Result | Coverage |
| --- | --- | --- |
| `WaterTest` | Passed (ON and OFF) | Includes `OceanFftSettingsValidateComposeWithParticlesAndSync` (validation, CPU FFT + `WaveParticle` composition, Gerstner fallback, `oceanFft` sync state) |
| `Water.InterfaceTest` | Passed (ON and OFF) | Pure `Water.Interface` contracts including `WaterFftSpectrum` with Core-only linkage |
| `Water.AssetsTest` | Passed | `OceanFftSettings` metadata registration and `V4OceanFftAndSyncStateBinaryRoundTripAndCorruptionRejection` (`WaterArchive` v4 + transactional `SaveWaterSyncState`/`LoadWaterSyncState`) |
| `Water.RenderTest` | Passed | `WaterPayload` v5 encoding/decoding, `fft.enabled` bool validation, and `OceanFftDisabledSkipsFftPassesAndCustomSettingsRoundTrip` (FFT pass skip + `water.fft.fallback` binding) |
| `Water.WorldTest` | Passed | Subsystem lifecycle, reset revocation, typed body components, transform tracking, surface drifters |
| `Water.ModuleTest` | Passed | Dynamic module loading and cross-DLL service contracts |
| `Water.RenderAdaptorTest` | Passed | `AuroraMesh`/`AuroraTexture` resolution and same-epoch `releasedResources` |
| `Water.EditorTest` | Passed | `View -> Water Debug` action registration, cycling, and `WaterDebugViewOverride` |
| `EditorShellTest --gtest_filter="*Water*"` | 4/4 passed | Reflected editing, undo/redo, save/reload, play preview, multi-body Weather+Drifter worlds, Showcase worlds |
| `Water.NativeTest` (host Metal GPU, Apple M4) | 12/12 passed | Includes `FftCpuSamplingMatchesGpuHeightmapAndCustomParamsWork`: `t=0.00 cpu=0.5947 gpu=0.4353 err=0.1594`, `t=0.75 cpu=-0.0676 gpu=-0.0824 err=0.0147`, `t=1.50 cpu=-0.9394 gpu=-1.0000 err=0.0606`, `t=2.25 cpu=-1.4540 gpu=-1.4706 err=0.0166` (all `<= 0.25 m`); 1440p benchmark `full_ocean=4.958 ms`, `water_delta=3.112 ms`, `mergedRP=1`, `mergedSub=2`, `memoryless=4`, `savedKB=72000`, `elidedStores=3`; multi-client sync `postMismatch=0/65536` |
| `python3 python/shader_headers.py --config engine/water/resources.json --check` | Passed | Generated `.slangh` headers match declarations |
| `python3 python/tests/test_cmake_source_ownership.py` | 26 tests, OK (1 skipped) | Production source ownership audit |
| Coding rules scan (`engine/water/`) | Passed | Zero `throw`/`try`/`catch`/`dynamic_cast` violations |

## Phase 2A changes summary

- Added `engine/water/core/include/water/wave/WaterFftSpectrum.h` and `engine/water/core/src/wave/WaterFftSpectrum.cpp` (`OceanFftSettings`, `ValidateOceanFftSettings`, `OceanFftResolvedParams` + `MatchesH0`, `EstimateJonswapRms`, `ResolveOceanFftRuntimeParams`, `OceanFftH0Table` + `BuildOceanFftH0Table`, `OceanFftCpuField` 64×64 2D Radix-2 IFFT with GPU 256×256 Nyquist mask and texel-center shift `0.5 * 64 / 256`).
- Added `SampleNonGerstnerWave` on `IWaterWaveField` (`GerstnerWaveField`, `CompositeWaveField`), wired `OceanFftSettings` into `OceanBodyParams`, `WaterRenderBodyDraw`, and `WaterBodySyncState`, and updated `OceanWaterBody`/`OceanWaterSurface` for cached CPU FFT + `WaveParticle` composition and Gerstner fallback.
- Bumped `WaterPayload` to v5 with `fft.enabled` bool-byte validation and switched `WaterRenderFeature` to shared `ResolveOceanFftRuntimeParams` / `OceanFftResolvedParams::MatchesH0` (removing duplicated constants and `FftH0CacheKey`).
- Bumped `WaterArchive` to v4, serialized `OceanFftSettings` in `SaveOceanParams`/`LoadOceanParams`, added transactional `SaveWaterSyncState`/`LoadWaterSyncState` (`SYNC_MAGIC = 0x57545359`), and registered `OceanFftSettings` and `OceanBodyParams::fft` in `Water.Metadata`.
- Updated `docs/features/water-system-design.md` to document Phase 2A as delivered.

## Notes & deferred boundaries

- Terminal sandbox blocks `MTLCreateSystemDefaultDevice`; `Water.NativeTest` ran on the host Metal GPU.
- Windows/DX12/Vulkan live GPU execution remains to be verified on CI / Windows hardware.
- Pre-existing unrelated failures in `python/tests/test_shader_project.py` (for `particle` and `weather` request counts) were left untouched.
- No OpenSpec archive or git commit was performed for `add-water-fft-config-and-sync-codec` pending user confirmation.
