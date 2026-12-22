## 1. Aurora adaptor

- [x] 1.1 Create the `plugins/vegetation` aurora adaptor (`Vegetation.Adaptor`) and `Vegetation.AuroraRender` module registration, registering `AuroraSceneVegetationRenderFactory` with `VegetationRenderFactory` and `VegetationRenderSource` with `SceneRenderExtensionSourceRegistry` (`BuiltinRenderFeatureIndex::VEGETATION = 12`)
- [x] 1.2 Implement GPU population and per-instance culling (`CSResetVegetationArgs` + `CSPopulateAndCullVegetation` -> `DrawIndexedIndirect`) consuming core-provided plain data, plus bit-exact CPU fallback (`CullInstancesCpu` -> direct `DrawIndexed`)
- [x] 1.3 Implement instanced 9-blade 3D tuft (near) and crossed 7-blade procedural billboard (far) tiers with smooth density LOD cross-fade
- [x] 1.4 Implement global wind field deformation (`VegetationWindConfig`) anchored at foliage roots
- [x] 1.5 Implement bounded 16-actor character interaction (`VegetationInteractor`) radially bending nearby vegetation
- [x] 1.6 Implement the dedicated foliage-lit pass (`GetOrder() = 25u`, `SupportsReverseDepth() = true`, `LoadOp::LOAD`) with wrap diffuse, backlit translucency, root-to-tip AO, height fog, and alpha-tested depth entry (`FSDepth`)
- [x] 1.7 Add vegetation shared shader headers (`VegetationPass.h`/`.slangh`, `VegetationCullPass.h`/`.slangh`) and Slang shaders (`VegetationFoliage.slang`, `VegetationCull.slang`) packaged through `plugins/vegetation/plugin.json` and `ShaderResources.Stage`

## 2. Culling

- [x] 2.1 Implement cell-level frustum + distance culling (`VegetationCellManager::CullVisibleCells`) using conservative bounds inflated by `maxVegetationHeight`
- [x] 2.2 Implement GPU per-instance frustum, distance, and density LOD culling in `CSPopulateAndCullVegetation` writing near/far `DrawIndexedIndirect` arguments
- [x] 2.3 Skip submitting/drawing empty (fully culled) cells and empty tiers without altering core residency or gameplay queries
- [x] 2.4 Validate culling, GPU/CPU parity, wind/interaction, and module lifecycle via `VegetationAdaptorTest`, `Vegetation.ModuleTest`, and Vulkan RTX 3080 `Vegetation.NativeTest`

## 3. Validation

- [x] 3.1 Build the engine targets and confirm `ShaderHeaders.Check`, `CMakeSourceOwnership`, `VegetationPluginTest`, `VegetationAdaptorTest`, `Vegetation.ModuleTest`, and `Vegetation.NativeTest` pass with zero regressions and zero Vulkan validation errors
