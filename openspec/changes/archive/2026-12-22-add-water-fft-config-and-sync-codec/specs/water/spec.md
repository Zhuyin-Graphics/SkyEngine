## ADDED Requirements

### Requirement: Authorable Ocean FFT settings and CPU/GPU JONSWAP spectrum alignment
`Water.Interface` SHALL define trivially copyable `OceanFftSettings`, `ValidateOceanFftSettings`, `OceanFftResolvedParams`, `ResolveOceanFftRuntimeParams`, `EstimateJonswapRms`, `OceanFftH0Table`, and `OceanFftCpuField` depending only on `Core`. Default `OceanFftSettings` values SHALL reproduce the Phase 1 3-cascade JONSWAP parameters (`389 m`, `79 m`, `13.7 m`, `fetch = 80000 m`, `foamScale = 2.8`). `OceanWaterBody`, `WaterRenderBodyDraw` (`WaterPayload` v5), `WaterBodySyncState`, and `Water.Metadata` SHALL carry and validate `OceanFftSettings`. `WaterRenderFeature` SHALL drive Compute FFT passes directly from `ResolveOceanFftRuntimeParams` and skip FFT passes (binding the fallback image) when `fft.enabled` is false. `OceanWaterSurface::SampleSurface` SHALL evaluate the cached CPU 64×64 2D IFFT field (matching GPU `FFT_N = 256` Nyquist cutoff, cascade rotations, repeat-wrap bilinear sampling, and 1 Eulerian fixed-point correction step) while composing non-Gerstner wave fields (`WaveParticle`) via `IWaterWaveField::SampleNonGerstnerWave`, and SHALL fall back to analytical Gerstner when FFT is disabled.

#### Scenario: CPU FFT ocean sampling matches GPU heightmap and respects custom settings
- **WHEN** `OceanWaterBody` is configured with default or custom `OceanFftSettings` and rendered on the GPU
- **THEN** `OceanWaterSurface::SampleSurface` height closely matches the GPU heightmap across multiple timestamps, custom `amplitudeScale` and `cascadeLengths` alter both CPU and GPU surfaces, and `fft.enabled = false` falls back to analytical Gerstner while skipping FFT compute passes

#### Scenario: WaveParticle impulses compose with FFT ocean sampling
- **WHEN** an `OceanWaterBody` with `fft.enabled = true` uses a `CompositeWaveSimulator` combining `GerstnerWaveSimulator` and `WaveParticleSimulator`
- **THEN** `SampleSurface` adds the `WaveParticle` disturbance on top of the FFT surface without double-counting Gerstner waves

### Requirement: Transactional binary codec for WaterSessionSyncState and Archive v4
`Water.Assets.Static` (`WaterArchive` v4) SHALL serialize `OceanBodyParams::fft` inside `SaveWaterBody`/`LoadWaterBody` and `SaveWaterCheckpoint`/`LoadWaterCheckpoint`, and SHALL provide `SaveWaterSyncState` / `LoadWaterSyncState` (`SYNC_MAGIC`) for `WaterSessionSyncState` including clock payload, global transition state, optional `externalWind`, capability flags, body sync records, optional `oceanFft`, and recursive simulator sync states. Decoding SHALL validate magic, version, bool bytes, enum ranges against `END`, array/depth bounds, and `ValidateWaterSessionSyncState`, rejecting invalid or legacy payloads without mutating the destination object.

#### Scenario: Multi-body sync state binary round-trip and corruption rejection
- **WHEN** a `WaterSessionSyncState` containing custom `oceanFft`, `WaveParticle` records, and `externalWind` is serialized via `SaveWaterSyncState` and decoded via `LoadWaterSyncState`
- **THEN** all fields round-trip accurately, while truncated, version-mismatched, bad-bool, or out-of-range enum payloads fail explicitly and leave the destination `out` unchanged
