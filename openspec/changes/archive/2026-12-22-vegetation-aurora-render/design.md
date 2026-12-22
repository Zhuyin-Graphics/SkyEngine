## Context

The vegetation core delivers the surface provider seam (`IVegetationSurfaceProvider`), deterministic placement, cell streaming, asset/component, and the render adaptor seam (`engine/vegetation/include/vegetation/VegetationRenderAdaptor.h`: `IVegetationRenderAdaptor`, `VegetationRenderFactory`, plain-data `VegetationRenderCell`). Aurora renders scene extensions through `ISceneRenderExtension` + `ISceneRenderExtensionSource` + `SceneRenderExtensionSourceRegistry` (following the same architecture as `terrain-aurora-render`).

## Goals / Non-Goals

**Goals:**

- Implement the Aurora vegetation render layer (`Vegetation.Adaptor` static library + `Vegetation.AuroraRender` dynamic module) with GPU-driven culling/population (`DrawIndexedIndirect`) and CPU-fallback parity (`DrawIndexed`).
- Keep `engine/vegetation` (`Vegetation`) and `plugins/vegetation/runtime` (`Vegetation.Static`) 100% free of Aurora/RHI headers and GPU resources.
- Support near instanced 3D foliage tufts + far procedural billboard patches with smooth density LOD cross-fade, global wind deformation, bounded 16-actor character interaction, dedicated foliage-lit shading, Reverse-Z compositing over terrain (`GetOrder() = 25u`), and cell + per-instance culling.

**Non-Goals:**

- Changing core deterministic placement, cell streaming, asset format, or component reflection.
- Editor foliage painting / sculpting UI (owned by `vegetation-editor-tools`).

## Decisions

- **Plain-data seam extension**: `VegetationWindConfig`, `VegetationInteractor`, `VegetationSpeciesStyle`, and `VegetationRenderConfig` (including `preferGpuDriven = true`) live in `engine/vegetation/include/vegetation/VegetationRenderAdaptor.h` using only Core math types. `IVegetationRenderAdaptor` adds default no-op hooks (`OnWorldAttached`, `OnWorldDetached`, `OnRenderConfigChanged`, `OnInteractorsUpdated`) so existing minimal adaptors remain source-compatible.
- **Aurora scene extension wiring**: `VegetationAuroraRenderModule` (`Vegetation.AuroraRender`) creates a shared `VegetationRenderSource` (`BuiltinRenderFeatureIndex::VEGETATION = 12`), registers it with `SceneRenderExtensionSourceRegistry`, and registers `AuroraSceneVegetationRenderFactory` with `VegetationRenderFactory`. `VegetationSystem` lazily acquires its adaptor and pushes incremental cell deltas + config/interactor updates into `VegetationRenderSource`, which serializes binary payloads into `FramePacket::extensions`.
- **Two-level culling + dual GPU/CPU parity**:
  1. `VegetationCellManager` maintains per-world resident cells and performs conservative CPU cell-level frustum + distance culling (inflating cell AABB by `maxVegetationHeight` and skipping empty cells without mutating core residency).
  2. When `preferGpuDriven` is enabled and compute shaders are available, `CSResetVegetationArgs` + `CSPopulateAndCullVegetation` (`FrameComputePass`) perform per-instance frustum, distance, and density LOD culling and atomically compact near/far `GpuVegetationInstance` buffers + two `DrawIndexedIndirect` argument structs (near @ offset 0, far @ offset 20).
  3. When `preferGpuDriven = false` (or compute shaders are unavailable on a backend), `VegetationCellManager::CullInstancesCpu` executes identical frustum/tier/density math and emits direct instanced `DrawIndexed` draws skipping empty tiers — verified bit-exact (`meanChannelDiff = 0.0000`) against GPU-driven on Vulkan RTX 3080.
- **Dedicated foliage-lit pass & procedural geometry/silhouettes**: `VegetationGeometry` generates a 9-blade slender arcing 3D tuft mesh (near) and 2 crossed vertical quads (far). `VegetationFoliage.slang` deforms vertices by the global wind field + up to 16 bounded character interactors, carves far billboards into a 7-blade grass tuft silhouette shared between `FSMain` and `FSDepth`, biases foliage normals upward for terrain-matched lighting without black backfaces, and combines wrap diffuse, backlit subsurface translucency, root-to-tip AO, tip sheen, and height fog (`GetOrder() = 25u`, `LoadOp::LOAD`, `SupportsReverseDepth() = true`).
- **Shader packaging**: Shared C++/Slang uniforms (`VegetationPass.h` -> `VegetationPass.slangh`, `VegetationCullPass.h` -> `VegetationCullPass.slangh`) and `.slang` sources are owned by `plugins/vegetation/plugin.json` (`owner: "vegetation"`) and staged via `ShaderResources.Stage`.

## Risks / Trade-offs

- [Aurora compute availability] -> Soft fallback to `CullInstancesCpu` + direct instanced `DrawIndexed` with warning log if compute shaders fail to compile; also selectable directly via `VegetationRenderConfig::preferGpuDriven = false`.
- [Overdraw and distant billboard popping] -> Density LOD thinning + smooth tier cross-fade + procedural 7-blade billboard silhouette cutout + conservative cell culling.

## Delivered Rollout

1. Extended render-agnostic seam in `engine/vegetation` and wired `VegetationSystem`.
2. Added `VegetationGeometry`, `VegetationCellManager`, `VegetationRenderFeature`, `VegetationRenderSource`, `Vegetation.AuroraRender` module, and `modules_{editor,game}.json` entries.
3. Added Slang shaders, shared pass headers, and `plugin.json` / `ShaderResources.Stage` packaging.
4. Verified with `CMakeSourceOwnership`, `ShaderHeaders.Check`, `VegetationPluginTest`, `VegetationAdaptorTest`, `Vegetation.ModuleTest`, and real Vulkan RTX 3080 `Vegetation.NativeTest` (with validation layers enabled).
