# Design: Expand Weather Gameplay and Authoring

## Module Layering & Ownership

Follows `engine/particle/{core,assets,adaptor,builder,editor}` strictly:

- `engine/weather/core` (`Weather.Interface`, `Weather`): pure CPU contracts, layered `WeatherSession`, `EvaluatePrecipitationAt`, and `WeatherSnapshot::Sample` spatial volume evaluation. Depends ONLY on `Core`.
- `engine/weather/assets` (`Weather.Assets.Static`, `Weather.Metadata`): unique metadata owner (`WeatherMetadata` + `WeatherPresetAsset` registration + `WeatherPresetSourceData` JSON parser/writer + binary `WeatherArchive` v1/v2 codecs). Depends on `Weather.Interface`, `Framework`.
- `engine/weather/builder` (`Weather.Builder.Static`, `Weather.Builder` gated by `SKY_DEVELOP`): offline `.wpreset` -> `WeatherPresetAsset` cook builder. Depends ONLY on `Weather.Interface`, `Weather.Assets.Static`, `Framework`. No World, Runtime, Render, or Editor dependencies.
- `engine/weather/adaptor` (`Weather.Adaptor.Static`, `Weather.World`): `WeatherSystem` + `WeatherVolumeComponent` (with persistent reference collector for `presetAsset`) + `WeatherVolumeRegistry`. Links `Weather.Assets.Static` (bottom-up) to resolve optional `WeatherPresetAsset` UUID references on volumes.
- `engine/weather/adaptor/render` (`Weather.RenderAdaptor.Static`, `Weather.Render`): evaluates `EnvironmentFrame` per `(World, ViewportId)` at `SceneExtensionSourceView::cameraPosition` when spatially varying weather fields and volumes are active, while keeping celestial light evaluation planetary per World.
- `engine/weather/editor` (`Weather.Editor.Static`, `Weather.Editor`): `.wpreset` reflected asset editor (`IAssetViewProvider` + `IAssetViewDocument` + `IAssetViewDataProvider`) and dockable `"weather.preview"` live preview panel registered via `EditorPanelProviderRegistry` + `ReflectedFormSlot` + `EditorActionRegistry`. Depends on `Weather.Interface`, `Weather.Assets.Static`, `Framework`, `EditorCore`, `EditorUi`, `EditorWidgets`. Never depended on by core/adaptor/render/builder.

## Layered Weather Blending

- Appends `SET_LAYER` and `CLEAR_LAYER` to `WeatherCommandType` before `END` (preserving all existing enum numeric values).
- `WeatherCommand` carries `std::string layerId`, `int32_t priority`, `float weight` in addition to `target` and `value` (fade duration seconds).
- `WeatherCheckpoint` stores `std::vector<WeatherLayerState> layers` (bounded by `WeatherLimits::MAX_LAYERS = 32`).
- `EvaluateWeather(checkpoint)` evaluates the base `source -> target` Hermite transition, then blends active layers sorted deterministically by `(priority ASC, id ASC)` using Hermite smoothstep on `[fadeStart, fadeStart + fadeDuration]` between `sourceWeight` and `targetWeight`.
- Completed `CLEAR_LAYER` entries whose target weight is `0` and `simulationSeconds >= fadeStart + fadeDuration` are pruned automatically during `Advance`.
- Binary `WeatherArchive` writes `CHECKPOINT_VERSION = 2` (with layers) and remains backward-compatible with `VERSION = 1` (loading empty layers).

## Spatial Weather Volumes

- `WeatherVolumeShape { BOX, SPHERE, END }` with explicit `END` sentinel.
- `WeatherVolume` holds `{ Uuid id, WeatherVolumeShape shape, Matrix4 worldToLocal, Vector3 halfExtents, float radius, float blendDistance, int32_t priority, float weight, WeatherState state }`.
- `WeatherSession::SetVolumes` validates all volumes (bounded by `WeatherLimits::MAX_VOLUMES = 256`), sorts them deterministically by `(priority ASC, id ASC)`, and publishes them into `WeatherSnapshot::volumes`.
- `WeatherSnapshot::Sample(pos, out)` starts from `state` (global base + active layers) and blends each volume in sorted order using signed outer distance in local space (`worldToLocal * pos`), C1 Hermite falloff over `blendDistance`, and `alpha * weight`. When `volumes.empty()`, it takes a zero-overhead fast path.
- `WeatherVolumeComponent` attaches per `(world, actor)` in `WeatherVolumeRegistry` (`Singleton`) and registers a `PersistentReferenceCollector` for `presetAsset`. In `WeatherSystem::PreTick`, active enabled volumes compute `worldToLocal` from `TransformComponent::GetWorldMatrix()` (rejecting/skipping singular matrices cleanly without throwing or producing NaNs), resolve optional `presetAsset` UUID asynchronously via `AssetManager`, and push the resulting vector to `WeatherSession` before `Advance`.

## Editor Integration & UI Compliance

- Consumes `EditorPanelProviderRegistry` (`Singleton` in `EditorUi`) and `ReflectedFormSlot` (`EditorWidgets`) so `Weather.Editor` registers its dockable panel without Sandbox linking Weather types.
- `Weather.Editor` strictly uses `ReflectedFormView` + `CommandService` + `EditorActionRegistry` + `UiSkin`/`UiTheme` with zero hand-drawn config forms.
- `WeatherPreviewPanelProvider` binds a reflected `WeatherPreviewControls` struct to `ReflectedFormSlot`, reading/sending commands to the active `EditorWorldContext` World's `IWeatherSession` via `Interface<IWeatherWorldProvider>` without mutating or dirtying scene documents.
