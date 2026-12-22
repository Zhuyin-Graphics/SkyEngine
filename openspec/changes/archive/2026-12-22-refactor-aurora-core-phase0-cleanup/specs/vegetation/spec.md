## MODIFIED Requirements

### Requirement: Render adaptor seam

The core SHALL define a render adaptor/factory seam and hand over plain data, and the aurora module SHALL register an adaptor implementation via `std::shared_ptr<VegetationRenderFactory::Impl>` so factory lifetimes remain safe across DLL heap boundaries, while `Vegetation.Adaptor` links only core/adaptor render targets (without `Aurora.ShaderCompiler.Static` or `Aurora.Pipeline.Static`), `configs/modules_editor.json` declares `Vegetation.AuroraRender` as an optional dependency of `SandboxModule`, and vegetation shader companions declare valid entry points conforming to `ParseShaderCompanion`.

#### Scenario: Core has no renderer dependency

- **WHEN** the core vegetation module is compiled
- **THEN** it SHALL NOT include or link aurora, render, or RHI types

#### Scenario: Register the aurora adaptor safely across DLL boundaries

- **WHEN** the `Vegetation.AuroraRender` plugin module is initialized in editor or runtime hosts and later shut down
- **THEN** it SHALL register its factory via `std::shared_ptr<VegetationRenderFactory::Impl>` so destruction runs in the allocating DLL, and editor module manifests SHALL declare `Vegetation.AuroraRender` as an optional dependency of `SandboxModule`

#### Scenario: Alternative adaptor

- **WHEN** a different render adaptor implementation is registered
- **THEN** the core SHALL drive it through the same seam without code changes
