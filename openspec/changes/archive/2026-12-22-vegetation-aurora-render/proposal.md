## Why

`vegetation-large-world` delivered the render-agnostic core (surface seam, placement, streaming, asset, component) and the render adaptor seam (`VegetationRenderFactory` / `IVegetationRenderAdaptor`). This change implements the Aurora `ISceneRenderExtension` vegetation render layer, GPU-driven culling + CPU fallback parity, wind/interactor deformation, foliage-lit shading, and culling scheme.

## What Changes

- Extend `engine/vegetation` plain-data render seam (`VegetationWindConfig`, `VegetationInteractor`, `VegetationSpeciesStyle`, `VegetationRenderConfig`, optional cell bounds/density, and no-op default hooks on `IVegetationRenderAdaptor`) and wire `VegetationSystem` without introducing any Aurora/RHI dependency in core.
- Register `BuiltinRenderFeatureIndex::VEGETATION = 12` and implement `VegetationRenderFeature` (`aurora::ISceneRenderExtension`, `GetOrder() = 25u`, `SupportsReverseDepth() = true`), `VegetationRenderSource`, `AuroraSceneVegetationAdaptor`, `AuroraSceneVegetationRenderFactory`, and the `Vegetation.AuroraRender` dynamic module (registered in `configs/modules_editor.json` and `configs/modules_game.json`).
- Implement dual GPU-driven (`CSResetVegetationArgs` + `CSPopulateAndCullVegetation` -> `DrawIndexedIndirect`) and CPU-fallback (`CullInstancesCpu` -> direct instanced `DrawIndexed`) culling and tier population paths with bit-exact parity (`preferGpuDriven` switch + graceful compute-shader fallback).
- Implement near 9-blade curved 3D foliage tuft meshes and far crossed 7-blade procedural silhouette billboard patches with smooth density LOD cross-fade.
- Implement global wind field deformation and bounded 16-interactor character displacement in `VegetationFoliage.slang`, rendered in a dedicated foliage-lit pass (upward-biased foliage normal blending, wrap diffuse, backlit subsurface translucency, root-to-tip AO, specular sheen, exponential height fog, plus `FSDepth` alpha-tested depth entry).
- Implement conservative cell-level frustum + distance culling (bounds inflated by `maxVegetationHeight`), skipping empty cells without altering core residency or gameplay queries.
- Package shared shader declarations (`VegetationPass.h`, `VegetationCullPass.h`) and Slang shaders via `plugins/vegetation/plugin.json` (`owner: "vegetation"`) into `ShaderResources.Stage`, and add headless (`VegetationAdaptorTest`, `Vegetation.ModuleTest`) and Vulkan RTX 3080 (`Vegetation.NativeTest`, `LABELS gpu`) verification tests.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `vegetation`: aurora vegetation render adaptor (GPU population + CPU fallback parity, tiers, wind, interaction, foliage pass, culling).

## Impact

- `engine/aurora/adaptor`, `engine/vegetation`, `plugins/vegetation/{runtime,adaptor,assets}`, `plugins/vegetation/plugin.json`, `CMakeLists.txt`, `configs/modules_{editor,game}.json`.
- No new third-party dependencies; `Vegetation` and `Vegetation.Static` remain completely free of Aurora/RHI headers.
