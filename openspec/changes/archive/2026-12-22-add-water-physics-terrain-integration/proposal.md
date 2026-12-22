# Proposal: Water Physics Buoyancy, Wake Emission & Terrain Bed-Height Integration

## Why

Phase 1 and Phase 2A delivered deterministic CPU/GPU water simulation, ocean FFT authoring, and sync codecs, along with pure stateless buoyancy and submersion math in `Water.Interface`. However, three integration seams remained disconnected:
1. Rigid bodies backed by `IPhysicsWorld` had no World component or `IPhysicsStepListener` bridge to apply pontoon buoyancy forces, hydrodynamic drag, and emit wake disturbances back into `WaterSession`.
2. `WaterSnapshot::SampleSurface` relied solely on each water body's constant authored bed elevation / depth instead of querying a live terrain heightfield for shallow shorelines and protruding dry land.
3. Engine rules forbid `engine/water` from including or linking feature plugins (`plugins/jolt`, `plugins/terrain`), requiring thin provider-side bridge targets.

## What Changes

- **`engine/water/core` (`Water.Interface`, `Water`, Core-only)**:
  - Add `IWaterBedHeightProvider` (`WaterBedHeight.h`) retained on immutable `WaterSnapshot`.
  - Apply bed-height overrides in `WaterSnapshot::SampleSurface` (excluding `WATERFALL`), clamping dry land (`bedHeight >= surfaceHeight`) to `waterDepth = 0`, `insideWaterBody = false`, and falling back to authored depth when unavailable.
  - Clamp `EvaluateWaterSubmersion` `immersionDepth` by `sample.waterDepth` when `sample.waterDepth > 0`.
  - Wire `SetBedHeightProvider` on `IWaterSession`, `WaterSession`, and `IWaterWorldProvider`.
  - Add `BuoyancyPontoonForce`, `EvaluateBuoyancyDetailed` (sharing one helper with `EvaluateBuoyancy`), `WaterWakeSettings`, `WaterWakeEmitterState`, `ValidateWaterWakeSettings`, and `EvaluateWakeDisturbance`.
- **`engine/water/assets` (`Water.Metadata`)**:
  - Register `WaterWakeSettings` with field range/label metadata.
- **`engine/water/adaptor` (`Water.Adaptor.Static` / `Water.World`)**:
  - Link `Physics` (engine interface target only, zero plugin dependencies) publicly in `Water.Adaptor.Static`.
  - Add `WaterBuoyancyComponent`, `WaterBuoyancyComponentData`, `WaterPhysicsBodyBinding`, `IWaterPhysicsBodyResolver`, and `WaterBuoyancyRegistry` (`Singleton<T>`), registered in `ReflectWaterBodyComponents`.
  - Implement `WaterPhysicsStepBridge` (`phy::IPhysicsStepListener`) inside `WaterSystem`, automatically syncing to the World's `Physics` subsystem to apply per-pontoon forces, angular damping, and wake disturbance commands without failing physics stepping on non-fatal water errors.
  - Forward `IWaterWorldProvider::SetBedHeightProvider` across session resets and detach cleanly on reset/teardown.
- **`plugins/terrain/water` (`TerrainWater`)**:
  - Add `TerrainWaterBedProvider` (thread-safe `std::shared_mutex` guard with `Detach()`) and `TerrainWaterBridge` binding `terrain::ITerrainSystem` to a `World` or headless `IWaterSession`.
- **`plugins/jolt/water` (`JoltWater`, gated by `SKY_BUILD_WATER`)**:
  - Add `JoltWaterBodyResolver` (`Singleton<T>`, implementing `IWaterPhysicsBodyResolver`) reading `PhysicsBodyComponent` handles for automatic buoyancy actor binding.
- **Tests & Docs**:
  - Add contract, session, metadata, adaptor, `TerrainWaterTest`, and real Jolt `JoltWaterTest` tests.
  - Update `docs/features/water-system-design.md` to record Phase 2B as delivered.

## Out of Scope

- No edits to `engine/core`, `engine/framework`, `engine/aurora`, `engine/content`, `engine/sandbox`, `engine/physics`, `engine/terrain`, or `python/`.
- Phase 2C rendering polish (underwater fullscreen volume fog/waterline post-process, directional shadow sampling, scene IBL/skybox reflection, configurable SSR tiers) remains planned.
