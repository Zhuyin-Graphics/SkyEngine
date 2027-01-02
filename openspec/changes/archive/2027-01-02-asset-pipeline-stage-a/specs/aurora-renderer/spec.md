## ADDED Requirements

### Requirement: Non-Blocking LodGroup Render-Bridge Evaluation & Hub Project Shader Bundle Parity

`LodGroupComponent`, `RenderSceneBridge`, `EditorRenderer`, and `SandboxModule` SHALL preserve non-blocking render-thread hot-reload semantics and uniform project shader availability across CLI and Hub startup flows:
- **Non-blocking `LodGroupComponent` evaluation in `RenderSceneBridge`**:
  - `LodGroupComponent` (`engine/aurora/adaptor/include/aurora/adaptor/components/LodGroupComponent.h`) SHALL expose non-blocking polling methods `ComponentPreparation PollLodGroupNonBlocking(std::string *outError = nullptr) const`, `const Asset<sky::aurora::LodGroup> *TryGetLodGroupAssetNonBlocking() const`, and `AssetLoadError GetLodGroupLoadErrorNonBlocking() const` that NEVER invoke `SyncLodGroupBlocking()` or `BlockUntilLoaded()`. Existing direct synchronous accessors (`GetLodGroupAsset`, `IsLodGroupLoaded`, `HasLodGroupFailed`, `GetLodGroupLoadError`) SHALL remain backward-compatible.
  - `RenderSceneBridge` actor evaluation (`engine/aurora/adaptor/src/renderer/RenderSceneBridgeActorEval.cpp`) SHALL evaluate `LodGroupComponent` strictly through `PollLodGroupNonBlocking`, `TryGetLodGroupAssetNonBlocking`, and `GetLodGroupLoadErrorNonBlocking`: when `ComponentPreparation::Preparing`, it SHALL set `out.keepDirty = true` and call `PreservePendingComponent(...)` without blocking on `BlockUntilLoaded()`; when `ComponentPreparation::Failed`, it SHALL report an error issue immediately without blocking; when `ComponentPreparation::Ready`, it SHALL read the loaded levels via `TryGetLodGroupAssetNonBlocking()`.
- **Hub-open project shader bundle parity**:
  - `EditorRenderer` (`engine/sandbox/render/include/editor/render/EditorRenderer.h` / `EditorRendererWindows.cpp`) SHALL expose `bool MergeProjectShaderBundle(const FileSystemPtr &shaderBundle, std::string &error)` which validates `shaderBundle` and its `assets/shaders` subsystem and transactionally merges project shader bundles into the shared `shaderResources.sources` (`ShaderFileSystem::LoadBundles`) without mutating existing engine bundles on error.
  - `SandboxModule::OpenProject(const std::string &skyprojPath)` (`engine/sandbox/module/src/SandboxModule.cpp`) SHALL stage and merge project shaders via `StageProjectShaderBundle` + `renderer.MergeProjectShaderBundle` whenever `!project.resourceModules.empty()` prior to `BuildEditor(...)`, logging an error and continuing with engine shader resources if staging or merge fails (matching `SandboxModule::Init()`).

#### Scenario: RenderSceneBridge evaluates loading/reloading LodGroupComponent without blocking and preserves prior render entities

- **WHEN** `RenderSceneBridge` evaluates an actor with a `LodGroupComponent` whose `LodGroup` asset is still in `AssetBase::Status::LOADING` (either initial load or async hot-reload after a previous valid frame)
- **THEN** `PollLodGroupNonBlocking()` returns `ComponentPreparation::Preparing` without calling `BlockUntilLoaded()`, `RenderSceneBridge` marks the actor dirty and preserves previously rendered entities via `PreservePendingComponent`, and transitions cleanly to the new LOD levels once async loading completes

#### Scenario: EditorRenderer transactionally merges project shader bundles on Hub project open

- **WHEN** `EditorRenderer::MergeProjectShaderBundle` receives a valid staged project shader bundle (or a null/corrupt/conflicting bundle)
- **THEN** valid project shader bundles become immediately readable in the shared `ShaderFileSystem` alongside engine bundles, while invalid or conflicting bundles return `false` with a non-empty diagnostic and leave previously registered engine bundles intact
