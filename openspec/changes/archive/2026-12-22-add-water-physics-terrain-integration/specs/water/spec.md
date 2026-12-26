## ADDED Requirements

### Requirement: Water Physics Buoyancy and Wake Integration
The Water subsystem SHALL evaluate per-pontoon buoyancy forces, hydrodynamic drag, and wake disturbance emission against immutable `WaterSnapshot` instances and bridge them cleanly to the World's `IPhysicsSystem` without depending on concrete physics backend plugins.

#### Scenario: Detailed pontoon force evaluation conserves clamped net force
- **WHEN** `EvaluateBuoyancyDetailed` evaluates a rigid body with one or more pontoons
- **THEN** the sum of reported per-pontoon forces equals `out.netForce` (including when `maxAcceleration` clamping is applied), and mismatched non-empty `outPontoonForces` buffers are rejected with `INVALID_ARGUMENT`.

#### Scenario: Wake disturbance emission respects speed thresholds, splash entry, and cooldown
- **WHEN** `EvaluateWakeDisturbance` evaluates a submerged body moving relative to water or entering the surface downward
- **THEN** no disturbance is emitted below `minRelativeSpeed`, splash entry or sustained motion after cooldown emits a validated `WaveDisturbance` clamped to `maxAmplitude`, and cooldown prevents emission spam.

#### Scenario: Physics step bridge drives dynamic rigid bodies and emits wakes safely
- **WHEN** a `World` runs with `WaterSystem`, `IPhysicsSystem`, and an enabled `WaterBuoyancyComponent` resolved via explicit binding or `IWaterPhysicsBodyResolver`
- **THEN** `BeforePhysicsStep` wakes submerged dynamic bodies, applies per-pontoon forces and angular drag decay, enqueues wake disturbances into `WaterSession`, and never halts physics stepping on non-fatal water queue errors.

### Requirement: Water Terrain Bed-Height Integration
The Water subsystem SHALL support optional terrain bed-height queries via `IWaterBedHeightProvider` retained on `WaterSnapshot`, with safe detachment and plugin-side provider bridges.

#### Scenario: Bed height overrides water depth, exposes dry land, and clamps submersion
- **WHEN** a `WaterSnapshot` carries an `IWaterBedHeightProvider` and `SampleSurface` hits a non-waterfall body
- **THEN** a finite bed height below `surfaceHeight` replaces `waterDepth` with `surfaceHeight - bedHeight`, a finite bed height at or above `surfaceHeight` reports `waterDepth = 0` and `insideWaterBody = false`, failed queries preserve authored depth, and `EvaluateWaterSubmersion` clamps `immersionDepth` to positive `sample.waterDepth`.

#### Scenario: Provider detachment keeps retained snapshots safe
- **WHEN** `TerrainWaterBridge::Teardown()` detaches its `TerrainWaterBedProvider` and the underlying `ITerrainSystem` is destroyed
- **THEN** queries through previously retained `WaterSnapshot` instances do not dereference the destroyed terrain system and cleanly fall back to authored water depth.
