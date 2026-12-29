## Context

Phase 2A builds on commit `ed31e3b9` (`water_module`) to eliminate the CPU/GPU ocean waveform divergence, expose FFT parameters for authoring and replication, and add binary serialization for `WaterSessionSyncState`.

## Goals / Non-Goals

**Goals:**
- Keep all FFT math, validation, resolution, and CPU 2D IFFT evaluation in `Water.Interface` (`water/wave/WaterFftSpectrum.h`), depending only on `Core`.
- Make `OceanFftSettings` defaults reproduce Phase 1 GPU constants bit-for-bit (`cascadeLengths = {389, 79, 13.7}`, `fetchMeters = 80000`, `foamScale = 2.8`, etc.).
- Match GPU shader `WaterFftHorizontal.slang` and `WaterFftVertical.slang` sign conventions, `PcgHash`, `BoxMullerGaussian`, `kNyq = pi * 256 / L`, and cascade rotations (`0°`, `+29°`, `-41°`), using 1 Eulerian fixed-point step in `OceanFftCpuField::Sample` to invert horizontal chop displacement.
- Cache `OceanFftH0Table` on `OceanWaterBody` (invalidated on `ApplySyncState` or H0 key change) and cache the evaluated `OceanFftCpuField` inside `OceanWaterSurface` behind a mutex so repeated `SampleSurface` calls on the same snapshot are fast and thread-safe.
- Keep `WaveParticle` disturbances composed cleanly on top of FFT ocean heights via `IWaterWaveField::SampleNonGerstnerWave`.
- Provide transactional `SaveWaterSyncState` / `LoadWaterSyncState` with full enum/bool/range/depth validation that preserves destination `out` on error.

**Non-Goals (Phase 2B/2C/3):**
- Physics rigid-body buoyancy bridge, Terrain bed-height integration, Particle/Audio hooks, underwater fullscreen fog/waterline post-processing, shadow sampling, IBL reflections, and spline editor tools.

## Decisions

- `CPU_FFT_N = 64` (`LOGN = 6`) evaluates all 3 cascades with `FFT_N = 256` Nyquist cutoff so the CPU field tracks the rendered ocean energy and wave shape closely while keeping snapshot evaluation lightweight.
- `WaterPayload` bumps `VERSION = 5` and validates `fft.enabled` as a canonical bool byte.
- `WaterArchive` bumps `VERSION = 4` (adding `OceanFftSettings` to `OceanBodyParams` and `SYNC_MAGIC = 0x57545359` for `SaveWaterSyncState`/`LoadWaterSyncState`); v3 payloads are explicitly rejected without mutating `out`.
- `WaterRenderFeature` deletes its duplicated local `EstimateJonswapRms` and hardcoded FFT constants and reuses `ResolveOceanFftRuntimeParams` and `OceanFftResolvedParams::MatchesH0`.
- `OceanWaterBody::BuildRenderDraw` scales `verticalBoundsPadding` by `std::max(1.f, params.fft.amplitudeScale)` when `fft.enabled`.
