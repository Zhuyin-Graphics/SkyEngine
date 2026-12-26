## 1. Core Contracts (`Water.Interface`, `Water`)

- [x] 1.1 Create `WaterBedHeight.h` (`IWaterBedHeightProvider`), wire `bedHeightProvider` through `WaterSnapshot`, `IWaterSession`, `IWaterWorldProvider`, and `WaterSession`, and clamp `EvaluateWaterSubmersion` immersion depth to positive `sample.waterDepth`.
- [x] 1.2 Add `BuoyancyPontoonForce`, `EvaluateBuoyancyDetailed`, `WaterWakeSettings`, `WaterWakeEmitterState`, `ValidateWaterWakeSettings`, and `EvaluateWakeDisturbance` in `WaterPhysics.{h,cpp}`.

## 2. Metadata & World Adaptor

- [x] 2.1 Register `WaterWakeSettings` in `Water.Metadata`.
- [x] 2.2 Link `Physics` in `Water.Adaptor.Static`, add `WaterBuoyancyComponent` / `WaterBuoyancyRegistry` / `IWaterPhysicsBodyResolver`, register reflection in `ReflectWaterBodyComponents`, and wire `WaterPhysicsStepBridge` + `SetBedHeightProvider` persistence into `WaterSystem`.

## 3. Provider-Side Thin Bridges

- [x] 3.1 Create `plugins/terrain/water` (`TerrainWater` static library + `TerrainWaterBedProvider` + `TerrainWaterBridge`).
- [x] 3.2 Create `plugins/jolt/water` (`JoltWater` static library gated by `SKY_BUILD_WATER` + `JoltWaterBodyResolver` singleton).

## 4. Tests, Docs & Verification

- [x] 4.1 Add tests in `WaterInterfaceTest`, `WaterTest`, `WaterArchiveTest`, `WaterWorldTest`, `TerrainWaterTest`, and `JoltWaterTest`.
- [x] 4.2 Update `docs/features/water-system-design.md`, verify ON/OFF builds, tests, `test_cmake_source_ownership.py`, `shader_headers.py --check`, write `verification.md`, and run `openspec validate add-water-physics-terrain-integration --strict`.
