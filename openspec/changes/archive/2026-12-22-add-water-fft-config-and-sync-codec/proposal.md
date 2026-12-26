## Why

Phase 1 delivered the 3-cascade JONSWAP Compute FFT GPU ocean pipeline and in-memory `WaterSessionSyncState`, but:
- FFT spectrum parameters (cascade lengths, fetch, amplitude/choppiness/foam scales, directional alignment, seeds) were hardcoded inside `WaterRenderFeature.cpp` and could not be authored per ocean body.
- CPU surface queries (`OceanWaterSurface::SampleSurface` used by buoyancy, swimming, and drifters) only evaluated analytical Gerstner waves instead of the rendered FFT ocean field.
- `Water.Assets.Static` lacked a binary codec for `WaterSessionSyncState` (`SaveWaterSyncState` / `LoadWaterSyncState`).

## What Changes

- Add `OceanFftSettings`, `OceanFftResolvedParams`, `OceanFftH0Table`, and `OceanFftCpuField` in `engine/water/core` (`Water.Interface`, Core-only dependencies), sharing the exact JONSWAP spectrum, `EstimateJonswapRms`, cascade rotations, and parameter resolution formulas between CPU and GPU.
- Add `OceanFftSettings fft;` to `OceanBodyParams`, `WaterRenderBodyDraw`, and `std::optional<OceanFftSettings> oceanFft;` to `WaterBodySyncState`, plus `SampleNonGerstnerWave` on `IWaterWaveField` so `WaveParticle` impulses compose cleanly on top of FFT ocean sampling.
- Align `OceanWaterSurface::SampleSurface` with the GPU Compute FFT ocean using a cached 64×64 2D Radix-2 IFFT per cascade with GPU-matched `kNyq` (`FFT_N = 256`), repeat-wrap texel-center bilinear filtering, and 1 Eulerian fixed-point correction step (falling back cleanly to analytical Gerstner when `fft.enabled == false`).
- Wire `OceanFftSettings` through `WaterPayload` (`VERSION = 5`) and `WaterRenderFeature` (replacing duplicated local FFT constants and `FftH0CacheKey`).
- Bump `WaterArchive` to `VERSION = 4` to serialize `OceanBodyParams::fft`, register `OceanFftSettings` in `Water.Metadata`, and add transactional `SaveWaterSyncState` / `LoadWaterSyncState` binary codecs.
- Add unit tests across `WaterTest`, `Water.AssetsTest`, `Water.RenderTest`, and a CPU-vs-GPU parity test in `Water.NativeTest`.

## Capabilities

### Modified Capabilities

- `water`: Authorable `OceanFftSettings`, shared CPU/GPU JONSWAP FFT evaluation with CPU surface sampling alignment, `WaterPayload` v5, `WaterArchive` v4, and transactional `SaveWaterSyncState`/`LoadWaterSyncState` binary codecs.

## Impact

Scoped strictly to `engine/water/{core,assets,render}` and `docs/features/water-system-design.md`. No changes to `engine/core`, `engine/framework`, `engine/aurora`, `engine/content`, `engine/sandbox`, or `python/`. Commit and archive remain user-controlled.
