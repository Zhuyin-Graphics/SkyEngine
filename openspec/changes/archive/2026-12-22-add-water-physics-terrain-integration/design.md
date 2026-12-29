# Design: Phase 2B Physics & Terrain Integration

## Architecture & Module Boundaries

- **`Water.Interface` (Core-only)**: Defines `IWaterBedHeightProvider`, `BuoyancyPontoonForce`, `EvaluateBuoyancyDetailed`, `WaterWakeSettings`, `WaterWakeEmitterState`, `ValidateWaterWakeSettings`, and `EvaluateWakeDisturbance`. Preserves strict Core-only linkage with zero `Framework`, `Physics`, `Terrain`, or `WaterSession` dependencies.
- **`Water` (Core host)**: `WaterSession` retains `std::shared_ptr<const IWaterBedHeightProvider>` and copies it onto every immutable `WaterSnapshot` published in `Publish()`. Calling `SetBedHeightProvider` republishes immediately when live.
- **`Water.Adaptor.Static` (Consumer adaptor)**: Links only engine interface target `Physics` (never `plugins/jolt` or `plugins/terrain`).
  - `WaterBuoyancyComponent` stores authorable hull pontoons (`MAX_BUOYANCY_PONTOONS = 8`), `BuoyancySettings`, `WaterWakeSettings`, and optional `massOverride`. It supports explicit `BindPhysicsBody` (for headless/fake physics tests) and automatic resolution via `Interface<IWaterPhysicsBodyResolver>`.
  - `WaterSystem` resolves `phy::IPhysicsSystem` via `world->GetSubSystem(Name(phy::PHYSICS_SYSTEM_NAME.data()))` and registers a `WaterPhysicsStepBridge` (`phy::IPhysicsStepListener`).
  - `WaterPhysicsStepBridge::BeforePhysicsStep` evaluates detailed pontoon forces against the latest immutable `WaterSnapshot`, wakes submerged bodies, applies forces at each pontoon's world position, applies exponential angular drag decay, and enqueues wake `APPLY_WAVE_DISTURBANCE` commands onto `WaterSession`. Non-fatal errors (such as command queue `CAPACITY` or paused/empty water) never return an error from `BeforePhysicsStep` so physics stepping cannot be stalled.
  - `WaterWorldProvider` persists per-world bed-height providers across `World::Reset()` until cleared or unregistered.
- **`plugins/terrain/water` (`TerrainWater`)**: Provider-side bridge depending on `Terrain`, `Water.Interface`, and `Framework`. `TerrainWaterBedProvider` guards the raw `const terrain::ITerrainSystem *` with a `std::shared_mutex` and clears it on `Detach()`, guaranteeing retained `WaterSnapshot` instances remain memory-safe after `TerrainSystem` destruction.
- **`plugins/jolt/water` (`JoltWater`)**: Provider-side bridge gated by `if (SKY_BUILD_WATER)` in `plugins/jolt/CMakeLists.txt`. Registers `JoltWaterBodyResolver` (`Singleton<T>`) with `Interface<water::IWaterPhysicsBodyResolver>` to expose `PhysicsBodyComponent` handles without reversing dependencies.

## Key Invariants

1. **Force conservation under clamping**: When `maxAcceleration` clamps `netForce` in `EvaluateBuoyancyDetailed`, the same scalar clamp factor multiplies every reported pontoon force so `sum(pf.force) == out.netForce`.
2. **Bed-height safety**: Only finite terrain heights override water depth; `WATERFALL` bodies keep authored depth; `bedHeight >= surfaceHeight` reports dry land (`waterDepth = 0`, `insideWaterBody = false`); missing/false queries fall back to authored depth.
3. **Submersion depth clamp**: `EvaluateWaterSubmersion` clamps `immersionDepth` to `sample.waterDepth` when `sample.waterDepth > 0`, ensuring shallow beds do not generate deep-water buoyancy.
4. **Error & RTTI hygiene**: Zero `throw`, `try`, `catch`, or `dynamic_cast` across all new and modified code.
5. **Cross-DLL uniqueness**: `WaterBuoyancyRegistry` and `JoltWaterBodyResolver` inherit `sky::Singleton<T>`. Component reflection remains solely owned by `ReflectWaterBodyComponents` in `Water.World`, and `WaterWakeSettings` reflection lives in `Water.Metadata`.
