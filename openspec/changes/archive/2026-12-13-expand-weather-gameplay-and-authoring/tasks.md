# Tasks: Expand Weather Gameplay and Authoring

## Milestone 1: WeatherPreset Asset, Offline Builder, and Metadata Polish
- [x] Add `WeatherPresetAsset`, `WeatherPresetSourceData` (`.wpreset` JSON), and `LoadWeatherPresetAsset` in `engine/weather/assets` (`Weather.Assets.Static` / `Weather.Metadata`)
- [x] Create `engine/weather/builder` (`Weather.Builder.Static`, `Weather.Builder`, `Weather.BuilderTest`) and wire CMake, `modules_editor.json`, `modules_asset_tool.json`, and `test_module_configuration.py`
- [x] Enrich `WeatherMetadata.cpp` (`LABEL`, `TOOLTIP`, `ORDER`, `RANGE_STEP`, `COLOR_SPACE`)
- [x] Add unit tests in `Weather.AssetsTest` and `Weather.BuilderTest`

## Milestone 2: Layered Weather Blending and Spatial Weather Volumes
- [x] Add named layer overrides (`SET_LAYER`, `CLEAR_LAYER`, `WeatherLayerState`) to `WeatherTypes`, `WeatherSession`, and `WeatherArchive` (v2 checkpoint with v1 backward compatibility)
- [x] Add `WeatherVolumeShape` / `WeatherVolume` and spatial evaluation in `WeatherSnapshot::Sample` / `SampleBatch`, `EvaluatePrecipitationAt`, and `WeatherSession::SetVolumes`
- [x] Add `WeatherVolumeComponent` (with `PersistentReferenceCollector`) and `WeatherVolumeRegistry` in `engine/weather/adaptor` with async `WeatherPresetAsset` resolution and `PreTick` transform gathering
- [x] Wire per-viewport `cameraPosition` sampling + per-view motion continuity in `EnvironmentFrameEvaluator` / `EnvironmentRenderSource`
- [x] Add unit tests across `WeatherTest`, `Weather.InterfaceTest`, `Weather.AssetsTest`, `Weather.WorldTest`, and `Weather.RenderAdaptorTest`

## Milestone 3: Weather.Editor Module
- [x] Create `engine/weather/editor` (`Weather.Editor.Static`, `Weather.Editor`, `Weather.EditorTest`) with `.wpreset` `IAssetViewProvider` / `IAssetViewDocument` / `IAssetViewDataProvider`
- [x] Implement dockable reflected `"weather.preview"` panel (`ReflectedFormSlot` + `EditorPanelProviderRegistry` + `EditorActionRegistry`) for live time-of-day seek, pause/resume, time scale, preset transitions, and `"editor.preview"` layer override
- [x] Wire `Weather.Editor` into `engine/CMakeLists.txt`, `engine/weather/CMakeLists.txt`, and `configs/modules_editor.json`

## Milestone 4: Docs and Verification
- [x] Update `docs/features/weather-system-design.md` with new targets, Preset assets, layered blending, and spatial volumes
- [x] Configure CMake, build all affected targets (including `AssetTool` and `SandboxEditor`), run all Weather C++ tests, `EditorShellTest`, `CMakeSourceOwnership`, and targeted `test_module_configuration.py`
