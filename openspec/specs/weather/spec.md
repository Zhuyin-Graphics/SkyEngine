# Weather Subsystem Specification

## Purpose

Defines Weather preset asset authoring and offline cooking, layered weather override blending, spatial weather volumes, and `Weather.Editor` live preview tooling.

## Requirements

### Requirement: WeatherPreset Asset and Offline Cook
The Weather subsystem SHALL provide a first-class `WeatherPresetAsset` (`ASSET_TYPE = "WeatherPreset"`, binary cooked product) authored from `.wpreset` JSON source files (`WeatherPresetSourceData`, pure `WeatherState`) and cooked offline by `Weather.Builder` without depending on World, Runtime, Render, or Editor modules.

#### Scenario: Cook and load valid preset
- **WHEN** `WeatherPresetBuilder` cooks a valid `.wpreset` JSON source containing `version = 1` and a valid `WeatherState`
- **THEN** it produces a binary `WeatherPresetAsset` product carrying `sourceHash` and the validated `WeatherState` that round-trips cleanly through `AssetManager` and `LoadWeatherPresetAsset`

#### Scenario: Reject invalid preset source or corrupt product
- **WHEN** a `.wpreset` source has an unsupported version, invalid field shape, or out-of-range `WeatherState` value, or a binary product is truncated/corrupt
- **THEN** cooking or loading fails explicitly with an error without mutating caller output state

### Requirement: Layered Weather Blending
`IWeatherSession` / `WeatherSession` SHALL support named weighted weather override layers via `WeatherCommandType::SET_LAYER` and `CLEAR_LAYER` (appended before `END`), blended deterministically over the base transition by `(priority ASC, id ASC)`, and persisted in `WeatherCheckpoint` v2 (while remaining able to load v1 checkpoints).

#### Scenario: Priority-ordered layer fade and clear
- **WHEN** two named layers with different priorities are applied via `SET_LAYER` and later removed via `CLEAR_LAYER`
- **THEN** `EvaluateWeather` and published `WeatherSnapshot` deterministically blend layers in ascending priority order using smoothstep fades and prune cleared layers once their fade completes

### Requirement: Spatial Weather Volumes
`WeatherSnapshot::Sample`, `SampleBatch`, and `EvaluatePrecipitationAt` SHALL evaluate sorted spatial `WeatherVolume` entries (Box and Sphere shapes with world-to-local transform, `blendDistance`, `priority`, and `weight`) in deterministic `(priority ASC, id ASC)` order. `WeatherVolumeComponent` SHALL publish active actor volumes to `WeatherSession` during `WeatherSystem::PreTick`, supporting both inline `WeatherState` and cooked `WeatherPresetAsset` references (declared via its `PersistentReferenceCollector`).

#### Scenario: Smooth spatial transition across overlapping volumes
- **WHEN** a position moves from outside a volume through its `blendDistance` falloff into its interior and into a higher-priority overlapping volume
- **THEN** `WeatherSnapshot::Sample` produces a continuous Hermite transition and higher-priority volumes take deterministic precedence

#### Scenario: Per-viewport environment sampling
- **WHEN** a World contains active spatial weather volumes and spatially varying weather bindings
- **THEN** `EnvironmentRenderSource` evaluates each viewport's environment frame at `SceneExtensionSourceView::cameraPosition` with independent per-viewport cloud motion continuity

### Requirement: Weather Editor Module
`Weather.Editor` SHALL register a reflected `.wpreset` asset editor (`IAssetViewProvider` + `IAssetViewDataProvider`) and a dockable reflected `"weather.preview"` panel via `EditorPanelProviderRegistry`, `ReflectedFormSlot`, and `EditorActionRegistry` for non-destructive live time-of-day and preset preview.

#### Scenario: Non-destructive live preview in Sandbox
- **WHEN** a user edits time-of-day, pause, time scale, or preview preset layer in `WeatherPreviewPanelProvider` for an active World
- **THEN** commands are dispatched to the live `IWeatherSession` without modifying authored scene components or dirtying the scene document
