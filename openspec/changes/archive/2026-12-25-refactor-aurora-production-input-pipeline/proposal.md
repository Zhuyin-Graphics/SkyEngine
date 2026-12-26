## Why

Prior work on `refactor/aurora-render-core` introduced `IRenderBackend`, `RenderResourceManager`, `UnifiedGeometryPool`, `BackendFrameOrchestrator`, and `MaterialParamBlob`, but left them disconnected on `MockRenderBackend` while live production still executes the legacy dual-track stack (`DeviceFrameContext`, `RenderDeviceSession`, `FrameScheduler`, `RuntimeFrameOrchestrator`, `ResourceCatalog`, `ResourceUploader`, `SceneAssetSource`, `PreparedRaster`, and Set-2 `ShaderParameterTransaction`). This change cuts the entire production rendering input pipeline over end-to-end onto a single-track L0–L5 architecture and deletes every replaced dual-track class in the same stage.

## What Changes

- **BREAKING (L1 Backend & Pure-Handle FrameGraph)**:
  - Extend `IRenderBackend` with surface acquire/query/present protocol, N-slot `FrameUploadArena`, split `CompileFrame` / parallel `EncodeFrame(compiled, ThreadPool&)` / `SubmitFrame` with GPU profile/telemetry collection, and full `BackendShaderDesc` (`bindingPolicies`, `parameterAliases`, `specialization`).
  - Switch `FrozenFrameGraph` / `FrameGraphData` / `FrameBindingGroup` from RHI raw/ref-counted pointers (`BufferPtr`, `ImagePtr`, `SamplerPtr`, `ShaderPtr`, `Device*`) to `BackendHandle<Tag>` plus lightweight immutable graph metadata so `AnalyzeFrameGraph` stays pure CPU.
  - Implement shared `RhiRenderBackendBase` and real native `VulkanRenderBackend`, `D3D12RenderBackend`, and `MetalRenderBackend` unifying Bindless and per-frame descriptor heaps (including DX12 content-deduplicated sampler tables under the 2048 hardware limit, Vulkan single partitioned `VK_EXT_descriptor_heap` / VK 1.2 Set 4, and Metal batched residency + handle-table buffer binding), async `SubmitUploadBatch`, and OS-native GPU completion wakeups.
  - **Delete**: `DeviceFrameContext`, `BackendFrameContext`, `{Vulkan,D3D12,Metal}DeviceFrameContext`, `RenderDeviceSession`, `FrameScheduler`, and duplicate backend worker `ThreadPool`s.
- **BREAKING (L0 Geometry Builder, L2 Thin OOP/RAII Proxies, Unified FrameOrchestrator & L4 AssetResourceFeeder)**:
  - Add L0 `MeshGeometryData` + chainable `MeshBuilder` (including `MeshBuilder::FromStreams` for `GeometryGenerator`) in `Aurora.ResourceData.Static`.
  - Demote zero-`Framework` render utilities (`RenderContributorRegistry`, `SceneExtensionRetirementQueue`, `ShaderCacheHost`, `RendererHost`, `SceneEntityIdAllocator`) from `Aurora.Adaptor.Static` to L2/L3.
  - Add L2 thin OOP/RAII resource proxies (`RenderMesh`, `RenderTexture`, `RenderMaterial`, `RenderMaterialInstance` backed by `{ResourceHandle<Tag>, std::weak_ptr<RenderResourceHost>}` with thread-safe `hostRefCount` release queueing, UI dirty-subrect `UpdateSubRegion`, and refcounted on-demand `SubscribeCpuGeometry`).
  - Cut `RendererProvider::Create` over to the single event-driven 3-domain `FrameOrchestrator` + `RenderResourceManager` + `UnifiedGeometryPool` + `IRenderBackend`.
  - Replace `SceneAssetSource`'s 7 parallel caches with a single cross-viewport shared `AssetResourceFeeder` supporting true per-asset `GetRevision()` and targeted single-UUID `AssetWatch` hot-reload.
  - **Delete**: `CpuRenderCoordinator`, `RuntimeFrameOrchestrator`, legacy `RuntimeShared.h` structs, `FrameGraphSession`, `ResourceCatalog`, `ResourceUploader`, `SceneGeometryCache`, old `SceneAssetSource` caches, `ResourceCpuReady` 64 MiB payload copies, and duplicate handle/state/format enums.
- **BREAKING (First-Class Material Template/Instance, MaterialBinder, Single-Pass Prepare & Set 2/Set 3 Hot Path)**:
  - Extend `MaterialSchema` with `MaterialSet2Layout` + `MaterialFieldLayout::byteOffset`; extend `MaterialParamBlob` with independent `samplers[]` and `bindlessUniformOffset`; add 256B-aligned persistent `MaterialParamBuffer` pool in `RenderResourceManager` with in-place Bindless index patching.
  - Split `MaterialTemplateSlot` and `MaterialInstanceSlot` end-to-end with `MaterialBinder` (load-time & live override packing + pre-extracted `SceneSurfaceFacts` including GI albedo/emissive) and canonical default instance for bare `Asset<Material>`.
  - Cut `ScenePrepareScheduler` over to single-pass lock-free O(1) `PagedSlotMap` reads emitting 48B POD `PreparedDrawItem[]` into per-worker double-buffered `FrameGraphArena[parity]` with persistent `(mesh, shader)` vertex-attribute cache.
  - Cut all pipeline stages (`Opaque`, `Shadow`, `DepthPrepass`, `Motion`, `Transparent`, `Highlight`, `Decal`) over to cross-stage/cross-frame `MaterialBindingCache` (active-slot filtering + empty-Set-2 `placeholderShader` + Bindless empty Set 2) and per-pass single `gSceneObjects[]` SSBO (Set 3) + 16B `FramePushConstants` + single `SceneDynamicBatchUploader` via `FrameUploadArena` (preserving Android Vulkan 1.1 budgets: VS `<= 3` SSBOs, FS `<= 3` SSBOs, SampledImages `<= 16`).
  - **Delete**: `PreparedRaster`, `SceneMaterialSchemaRef`, `BindSceneMaterial`, `FrameComposer::parameterGroups`, Set 2 `ShaderParameterTransaction` hot path, `ResolveSceneGiDiffuse` hardcoded `Lit.slang` lookup, and duplicated Motion/Highlight/Decal bindings and skinning/instancing upload helpers.
- **BREAKING (Zero-Copy Extension Snapshots, L2/L3 Plugin Decoupling & Unified LOD)**:
  - Migrate `RenderUiSnapshot`, `SceneViewSnapshot`, `ScenePostProcessSnapshot`, and `SceneHighlightSnapshot` to `ISceneExtensionSnapshot` and delete per-frame `FrameExtensionPayload::bytes` serialization.
  - Switch `DecodeTerrainRenderPayload` / `DecodeVegetationRenderPayload` to return `const T*` pointers, fix final-tile/cell GPU leak (`resident.empty() && pendingRemoved.empty()`), fix `ParticleRenderSource` `newSession` cache clearing order and mesh sharing via `SubscribeCpuGeometry`, remove `EditorPreviewSessions` `extraActors` per-frame full-world sync, fix `SceneOverlayRegistry` entity ID leak, and unify `LodGroupComponent` + `MeshAssetData::extraLods` FOV-aware LOD selection.
  - Introduce 3-header `Aurora.WorldBridge.Interface` so pure `*RenderFeature` modules (`Terrain`, `Vegetation`, `Particle`, `Weather`, `UI`) link only L2/L3 (zero `Framework`, zero `Aurora.Adaptor.Static`), and **delete** legacy `AuroraTerrainRenderAdaptor` and `AuroraVegetationRenderAdaptor`.

## Capabilities

### New Capabilities
<!-- None: all requirements belong to the canonical aurora-rhi and aurora-renderer domains per openspec/README.md. -->

### Modified Capabilities
- `aurora-rhi`: Unified production `IRenderBackend` across Vulkan/DX12/Metal/Mock, pure-handle `FrozenFrameGraph`, unified partitioned Bindless+frame descriptor heaps with DX12 sampler deduplication, OS-native GPU completion wakeups, and retirement of `DeviceFrameContext` / `BackendFrameContext`.
- `aurora-renderer`: Single-track L0–L5 production input pipeline (`MeshBuilder`, L2 thin OOP/RAII proxies, L2/L3 demoted registries, unified `FrameOrchestrator` + `RenderResourceManager`, `AssetResourceFeeder`, `MaterialTemplate`/`MaterialInstance` + `MaterialBinder` + `MaterialParamBuffer` + `MaterialBindingCache`, single-pass `PreparedDrawItem[]`, Set 3 Object SSBO + 16B `FramePushConstants`, zero-copy `ISceneExtensionSnapshot`, unified FOV-aware LOD, and 3-header `Aurora.WorldBridge.Interface`).

## Impact

- Affected targets: `Aurora.RHI.Interface`, `Aurora.RHI.Static`, `Aurora.FrameBackend.Static`, `Aurora.Vulkan`, `Aurora.DX12`, `Aurora.Metal`, `Aurora.ResourceData.Static`, `Aurora.Core.Static`, `Aurora.Pipeline.Static`, `Aurora.Assets.Static`, `Aurora.WorldBridge.Interface` (new interface target), `Aurora.Adaptor.Static`, `Aurora.Render`, `EditorRender`, `Aurora.Render.Editor`, `Terrain`, `Vegetation`, `Particle`, `Weather.Render`, `Navigation`, and their unit/GPU tests.
- Zero new third-party dependencies.
- Enforces `AGENTS.md` strict layering: pure render features stop at L2/L3 (zero `Framework`, zero `Aurora.Adaptor.Static`), cross-DLL registries use `sky::Singleton<T>`, zero `throw`/`try`/`catch`, zero `dynamic_cast`, and single-track cutover with immediate legacy deletion per stage.
