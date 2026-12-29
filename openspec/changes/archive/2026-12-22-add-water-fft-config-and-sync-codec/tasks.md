## 1. Shared FFT Config & CPU Evaluator

- [x] 1.1 Create `engine/water/core/include/water/wave/WaterFftSpectrum.h` and `engine/water/core/src/wave/WaterFftSpectrum.cpp` (`OceanFftSettings`, validation, `ResolveOceanFftRuntimeParams`, `EstimateJonswapRms`, `OceanFftH0Table`, `OceanFftCpuField`).

## 2. Core & Render Integration

- [x] 2.1 Add `SampleNonGerstnerWave` on `IWaterWaveField` (`GerstnerWaveField`, `CompositeWaveField`), wire `OceanFftSettings` into `OceanBodyParams`, `WaterRenderBodyDraw`, `WaterBodySyncState`, and align `OceanWaterSurface::SampleSurface` with CPU 64×64 2D IFFT + WaveParticle composition.
- [x] 2.2 Bump `WaterPayload` to v5 with `fft.enabled` bool validation and update `WaterRenderFeature` to consume `ResolveOceanFftRuntimeParams` (removing duplicated constants and `FftH0CacheKey`).

## 3. Assets, Sync Binary Codec & Metadata

- [x] 3.1 Bump `WaterArchive` to v4, serialize `OceanFftSettings` in `OceanBodyParams`, implement transactional `SaveWaterSyncState` / `LoadWaterSyncState`, and register `OceanFftSettings` in `Water.Metadata`.

## 4. Tests, Documentation & Verification

- [x] 4.1 Add unit tests in `WaterTest`, `Water.AssetsTest`, `Water.RenderTest`, and CPU-vs-GPU parity test in `Water.NativeTest`.
- [x] 4.2 Update `docs/features/water-system-design.md`, run full build/tests (including `Water.NativeTest` on host GPU and `SKY_BUILD_WATER=OFF`/`ON`), write `verification.md`, and run `openspec validate add-water-fft-config-and-sync-codec --strict`.
