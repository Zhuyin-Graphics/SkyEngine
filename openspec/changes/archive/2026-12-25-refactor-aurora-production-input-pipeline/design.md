## Context

On branch `refactor/aurora-render-core`, previous phases added `IRenderBackend`, `RenderResourceManager`, `UnifiedGeometryPool`, `BackendFrameOrchestrator`, and `MaterialParamBlob`, but left them connected only to `MockRenderBackend` unit tests while live production rendering still executed the legacy dual-track stack (`DeviceFrameContext`, `RenderDeviceSession`, `FrameScheduler`, `RuntimeFrameOrchestrator`, `ResourceCatalog`, `ResourceUploader`, `SceneAssetSource`, `PreparedRaster`, and per-draw Set-2 `ShaderParameterTransaction`).

Additionally, production audits exposed six structural defects across L0–L5:
1. Pointer-based `FrozenFrameGraph` (`BufferPtr`/`ImagePtr`/`SamplerPtr`/`ShaderPtr`/`Device*`) fractured the ABI against `IRenderBackend`'s `BackendHandle<Tag>`.
2. Host-side `SceneAssetSource` duplicated 7 parallel caches across Main + 16 Editor Previews + Particle + Nav, deep-copied up to 64 MiB into `FramePacket` (`ResourceCpuReady`), flushed the entire cache on single-UUID invalidation, and polluted unchanged revisions via global `loadedRevision`.
3. `MaterialInstance` flattened and recompiled full parent `MaterialPayload`s instead of sharing `MaterialTemplateSlot` + 256B-aligned `MaterialParamBuffer` slices, while Set-2 hot paths still ran double `ShaderParameterTransaction`s and Set-3 allocated 2×256B UBOs + `FrameBindingGroup` per draw.
4. External render features (`Terrain`, `Vegetation`, `Particle`, `Weather`, `UI`) were forced to link `Aurora.Adaptor.Static` (and `Framework`) because five zero-`Framework` render utilities (`RenderContributorRegistry`, `SceneExtensionRetirementQueue`, `ShaderCacheHost`, `RendererHost`, `SceneEntityIdAllocator`) resided in `adaptor`.
5. Vulkan, DX12, and Metal each split Bindless tables and per-frame descriptor heaps into duplicate heaps or left Metal bindless tables unbound.
6. Extension snapshots (`RenderUiSnapshot`, `SceneViewSnapshot`, `ScenePostProcessSnapshot`, `SceneHighlightSnapshot`, Terrain/Vegetation decoders) still serialized or deep-copied 3–5× per frame, Terrain/Vegetation leaked the final unloaded tile/cell when `resident.empty()`, `ParticleRenderSource` wiped `meshCache` after frame 1, `EditorPreviewSessions` triggered per-frame full-world sync via `extraActors`, `SceneOverlayRegistry` leaked entity IDs, and `LodGroupComponent` remained decoupled from `MeshAssetData::extraLods`.

## Goals / Non-Goals

**Goals:**
- Execute a strict **Single-Track Cutover** in 4 vertical stages (L1 → L2/L0/L4-Feeder → L3/Material/Prepare/Set2-3 → Extensions/Plugins/LOD), deleting every replaced dual-track file in the same stage.
- Enforce strict one-way **L0–L5 layering**:
  - **L0** (`Core`, `Aurora.RHI.Data.Static`, `Aurora.ResourceData.Static`): zero GPU, zero `Framework`; owns `MeshGeometryData` + `MeshBuilder` (including `FromStreams` for `GeometryGenerator`), `MaterialSchema` + `MaterialSet2Layout`, `Skin`, `LodGroup`, `AssetTags`.
  - **L1** (`Aurora.RHI.*`, `Aurora.FrameBackend.Static`, `Aurora.{Vulkan,DX12,Metal}`): unified `IRenderBackend` (real GPU backends + `MockRenderBackend`), pure-handle `FrozenFrameGraph`, unified partitioned Bindless+frame heaps, N-slot `FrameUploadArena`, async `SubmitUploadBatch`, OS-native completion wakeups.
  - **L2** (`engine/aurora/core` + dev-only `engine/aurora/shader`): zero `Framework`; public `IRenderer` + thin 16B OOP/RAII proxies (`RenderMesh`, `RenderTexture`, `RenderMaterial`, `RenderMaterialInstance`) + demoted registries (`RenderContributorRegistry`, `SceneExtensionRetirementQueue`, `ShaderCacheHost`, `RendererHost`, `SceneEntityIdAllocator`); internal single event-driven `FrameOrchestrator` + `RenderThreadSystem` + `RenderResourceManager` + `UnifiedGeometryPool` + `MaterialParamBuffer` + `MaterialBinder` + `RenderSceneStore` + single-pass `ScenePrepareScheduler`.
  - **L3** (`Aurora.Pipeline.Static` + pure external `*RenderFeature` modules): zero `Framework`, zero `Aurora.Adaptor.Static`; 11-stage `SceneRenderPipeline`, `MaterialBindingCache`, per-pass single Set-3 `gSceneObjects[]` SSBO + 16B `FramePushConstants`, `SceneDynamicBatchUploader`.
  - **L4** (`Aurora.Assets.Static`, 3-header `Aurora.WorldBridge.Interface`, app-host-only `Aurora.Adaptor.Static` + `Aurora.Render`): sole `Framework` bridge (`AssetResourceFeeder`, `RenderSceneBridge`, `RenderHostDriver`, `AuroraModule`).
  - **L5** (`EditorRender`, `Aurora.Render.Editor`, `Launcher`, Game/Script).
- Preserve all Android Vulkan 1.1 mobile limits (`<= 4` SSBOs/stage, `<= 16` SampledImages/stage) and DX12 hardware limits (`<= 2048` Shader-Visible Samplers).

**Non-Goals:**
- Introducing new third-party libraries or rewriting the verified `VulkanGraphCompiler`, `D3D12FrameCompiler`, `MetalFrameCompiler`, `FrameTransientPool`, or `RenderPassPlanner` algorithms (these are reused directly behind `RhiRenderBackendBase` and `{Vulkan,D3D12,Metal}RenderBackend`).
- Removing low-level `DirectFrameContext` used solely by standalone direct-RHI smoke tests in `Aurora.RHITest`.
- Modifying unrelated pre-existing `openspec/changes/add-aurora-auto-exposure/` or `sample/` files.

## Decisions

1. **Pure-Handle `FrozenFrameGraph` with Graph-Level Immutable Metadata Tables**:
   - `FrameGraphBuffer`, `FrameGraphImage`, `FrameBindingGroup`, `RasterDraw`, `FrameComputePass`, and `FrameCustomPass` carry generational `BackendHandle<Tag>` (`BufferHandle`, `ImageHandle`, `SamplerHandle`, `ShaderHandle`, `SurfaceHandle`) instead of `BufferPtr`/`ImagePtr`/`SamplerPtr`/`ShaderPtr`.
   - `FrameGraphData` stores deduplicated `GraphShaderMetadata{ShaderHandle, std::shared_ptr<const ShaderReflection>}`, `GraphSamplerMetadata{SamplerHandle, BackendSamplerDesc}`, and `FrameGraphBuffer::usage` so `AnalyzeFrameGraph` remains 100% pure CPU with zero device pointers while `RhiRenderBackendBase` resolves handles in O(1) via generational+epoch `SlotTable`s to hand native pointers to existing compilers.
2. **Real `IRenderBackend` Behind `Device::CreateRenderBackend` + `RhiRenderBackendBase`**:
   - Retaining `Instance::Acquire` and dynamic backend DLL loading while replacing `Device::CreateFrameContext` with `Device::CreateRenderBackend(const RenderBackendInit &)` avoids duplicating platform dynamic-loading code and allows `RhiRenderBackendBase` to share generational handle tables, N-slot `FrameUploadArena`, boundary state tracking (`TrackBuffer`/`TrackImage`), surface acquisition/present bookkeeping, readback queues, and `SerialRetirementQueue` coordination across Vulkan, DX12, and Metal.
   - `EncodeFrame` / `DispatchEncode` borrows L2's `RenderFramePool` (`sky::ThreadPool*`), deleting duplicate backend-owned worker `ThreadPool`s.
3. **Unified Partitioned Bindless + Per-Frame Descriptor Heaps**:
   - **Vulkan**: Single partitioned `VK_EXT_descriptor_heap` (`[0..maxBindless)` persistent + `[maxBindless..usable)` N-slot frame ring + driver-reserved tail); VK 1.2 fallback includes `indexingSetLayout` at reserved Set 4.
   - **DX12**: Single partitioned shader-visible `CBV_SRV_UAV` + `SAMPLER` heap with `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED`; cap `maxBindlessSamplers = 128` and deduplicate transient sampler descriptor tables by canonical `SamplerHandle[]` content key to stay strictly below the 2048 hardware sampler heap limit.
   - **Metal**: Bind `GetResourceTableBuffer()` / `GetSamplerTableBuffer()` to reserved high `[[buffer(N)]]` slots on render/compute encoders and batch residency via `[enc useResources:count:usage:stages:]`.
4. **Filament/Godot-4 Thin L2 OOP/RAII Proxies over Internal 8B Handles**:
   - `RenderMesh`, `RenderTexture`, `RenderMaterial`, `RenderMaterialInstance` each store `{ResourceHandle<Tag>, std::weak_ptr<RenderResourceHost>}` (16 bytes, zero `Device*`, zero synchronous GPU blocking).
   - Destructors lock `weak_ptr<RenderResourceHost>` safely (no-op if renderer shut down or `DeviceLost`), decrement `hostRefCount` under a lightweight mutex, and enqueue an 8B `ResourceReleaseOp` auto-drained by `IRenderer::TrySubmit`.
   - `RenderTexture::UpdateSubRegion` streams dirty UI atlas rectangles without copying full textures; `RenderMesh::SubscribeCpuGeometry` retains compact pickable/GI CPU geometry only while refcount > 0.
5. **True `MaterialTemplate` / `MaterialInstance` Split + `MaterialBinder` + Dual-Mode Set 2 / Bindless**:
   - `MaterialSchema` adds `MaterialSet2Layout` (`uniformBinding`, `uniformByteSize`, sorted `MaterialFieldLayout[]` with exact `byteOffset`, `textures[]`, `samplers[]`).
   - `MaterialParamBlob` separates `textures[]` and `samplers[]` with optional `bindlessUniformOffset`.
   - `RenderResourceManager` manages a 256B-aligned persistent GPU `MaterialParamBuffer` pool; `MaterialBinder` validates and packs overrides once at load/mutation time (plus pre-extracted `SceneSurfaceFacts` including GI albedo/emissive), so static materials incur zero per-frame UBO upload or packing.
   - `MaterialBindingCache[(ShaderHandle, MaterialInstanceResHandle)]` caches immutable Set-2 `FrameBindingGroup`s across stages and frames, filtering to the target shader's active Set-2 reflection slots (natively handling stripped Shadow/Motion slots and zero-Set-2 `placeholderShader`); Bindless shaders patch `uint32_t BindlessHandle.index` in-place in `MaterialParamBuffer` and leave Set 2 empty.
6. **Set 3 Single Object SSBO + 16B `FramePushConstants` (Zero `firstInstance` Divergence)**:
   - Direct and instanced draws bind one per-pass `gSceneObjects[]` SSBO (plus `gSkinPalettes`/`gInstanceMatrices`/`gPrev*` uploaded once per frame by `SceneDynamicBatchUploader` into `FrameUploadArena`) as Set 3, and pass 16B `FramePushConstants` (`{objectIndex, materialParamOffset, auxOffset, flags}`) per draw so `SV_InstanceID` remains strictly 0-based for `InstancedStaticMeshComponent` across SPIR-V, DXIL, and MSL without `gl_InstanceIndex` divergence.
   - Mobile Vulkan 1.1 budgets stay bounded: VS `<= 3 <= 4` SSBOs (skinning and instancing mutually exclusive), FS `3 <= 4` SSBOs, SampledImages `6 + 4 + 6 = 16 <= 16`.
7. **Three-Header `Aurora.WorldBridge.Interface` & Pure L2/L3 Render Features**:
   - Demoting `RenderContributorRegistry`, `SceneExtensionRetirementQueue`, `ShaderCacheHost`, `RendererHost`, and `SceneEntityIdAllocator` to L2/L3 (preserving `sky::Singleton<T>` across DLLs) lets all pure `*RenderFeature` targets link only L2/L3.
   - Plugin `*RenderSource` bridges that read `World*` link only `Aurora.WorldBridge.Interface` (`ISceneRenderExtensionSource`, `ISceneLightInputProvider`, `SceneRenderExtensionSourceRegistry`) + `Framework`, never `Aurora.Adaptor.Static`.

## Risks / Trade-offs

- **[Risk] Large Stage 1 ABI cutover touching RHI, FrameGraph, Core, Pipeline, and all 3 native backends** → **Mitigation**: Keep `RhiRenderBackendBase` thin and delegate directly to existing verified `VulkanGraphCompiler` / `D3D12FrameCompiler` / `MetalFrameCompiler` / `FrameTransientPool` / `RenderPassPlanner`; enforce blind-test TDD + live RTX 3080 `VK_EXT_descriptor_heap` + Validation ON verification after every single stage.
- **[Risk] Cross-platform Metal/Linux/Android/iOS compilation drift during Windows-hosted refactoring** → **Mitigation**: Maintain strict header/API parity in `MetalRenderBackend.mm` and `MetalFrameCompiler.mm`, run `test_cmake_source_ownership.py`, `shader_headers.py --check`, and `branch_audit.py` locally, and verify all 7 GitHub Actions CI jobs before merge.
- **[Risk] In-flight GPU safety during hot-reload, LRU eviction, or `MaterialParamBuffer` slice reuse** → **Mitigation**: Route every replaced GPU handle, `UnifiedGeometryPool` slice, and `MaterialParamBuffer` slice through `SerialRetirementQueue` gated on `completedSerial >= retireAfterSerial`, and guard `RenderResourceManager` frame-boundary mutations with `prepareReadDepth == 0` assertions/checks.
- **[Risk] Shader Set-3 ABI migration across built-in Slang shaders (`Lit`, `LitPbr`, `Transparent`, `Water`, `Motion`, `Shadow`, `SelectionMask`, `Decal`)** → **Mitigation**: Update C++ shared headers + run `shader_headers.py` regeneration and `--check` atomically in Stage 3, verified by GPU/native scene rendering tests across Opaque/Shadow/Depth/Transparent/Motion/Highlight/GI/TSAA.

## Migration Plan

Execute strictly in 4 single-track stages (each stage cuts over live production, deletes replaced dual-track files, and passes all local tests before advancing):
1. **Stage 1**: Real `IRenderBackend` (Vulkan/DX12/Metal/Mock) + pure-handle `FrozenFrameGraph` + unified partitioned Bindless/frame heaps; delete `DeviceFrameContext`, `BackendFrameContext`, `{Vulkan,D3D12,Metal}DeviceFrameContext`, `RenderDeviceSession`, `FrameScheduler`, duplicate backend `ThreadPool`s.
2. **Stage 2**: L0 `MeshBuilder`, L2 thin OOP/RAII proxies + demoted L2/L3 registries, unified single-track `FrameOrchestrator` + `RenderResourceManager` + `UnifiedGeometryPool`, single shared L4 `AssetResourceFeeder`; delete `CpuRenderCoordinator`, `RuntimeFrameOrchestrator`, `FrameGraphSession`, `ResourceCatalog`, `ResourceUploader`, `SceneGeometryCache`, old `SceneAssetSource` caches, `ResourceCpuReady` copies.
3. **Stage 3**: `MaterialSet2Layout`, `MaterialTemplate`/`MaterialInstance` split, `MaterialBinder`, 256B `MaterialParamBuffer` + Bindless patching, `MaterialBindingCache`, single-pass `ScenePrepareScheduler` (`48B` `PreparedDrawItem[]`), Set 3 Object SSBO + 16B `FramePushConstants` + `SceneDynamicBatchUploader`; delete `PreparedRaster`, `SceneMaterialSchemaRef`, `BindSceneMaterial`, Set-2 `ShaderParameterTransaction` hot path, `ResolveSceneGiDiffuse` hardcoding.
4. **Stage 4**: Zero-copy `ISceneExtensionSnapshot` for UI/View/Post/Highlight, zero-copy `const T*` Terrain/Vegetation decoders + final-tile leak fix, Particle cache/mesh fixes, Preview `extraActors` removal + `SceneOverlayRegistry` ID recycling, unified FOV-aware LOD, 3-header `Aurora.WorldBridge.Interface` + L2/L3 plugin decoupling; delete `AuroraTerrainRenderAdaptor`, `AuroraVegetationRenderAdaptor`, legacy `FrameExtensionPayload::bytes` serializers.

## Stage 1 Exact Public C++ ABI Contract

Both Test Author and Implementer share this exact C++20 contract under `namespace sky::aurora` (zero `throw`/`try`/`catch`, zero `dynamic_cast`, exclusive `END` sentinels):

### `aurora/backend/BackendTypes.h` & `aurora/rdg/FrameExecutionTypes.h`
- `struct BackendFrameSlot { uint32_t slot = UINT32_MAX; uint64_t generation = 0; uint32_t epoch = 0; constexpr bool IsValid() const noexcept { return slot != UINT32_MAX && generation != 0 && epoch != 0; } bool operator==(const BackendFrameSlot &) const = default; };`
- `struct BackendUploadSlice { BufferHandle buffer; uint8_t *cpuPtr = nullptr; uint64_t offset = 0; uint64_t size = 0; uint64_t pageId = 0; };`
- `struct BackendShaderDesc { std::vector<ShaderStageArtifactPtr> stages; ShaderReflection reflection; std::optional<ShaderSpecialization> specialization; std::vector<ShaderBindingPolicy> bindingPolicies; std::vector<ShaderParameterAlias> parameterAliases; const char *debugName = nullptr; };`
- `struct AcquiredSurfaceImage { uint64_t acquireSerial = 0; ImageHandle image; Image::Descriptor descriptor; Extent2D extent{}; PixelFormat format = PixelFormat::UNDEFINED; SurfaceTransform transform = SurfaceTransform::IDENTITY; uint64_t revision = 0; };`
- `struct SurfaceAcquireResult : PresentationResult { AcquiredSurfaceImage acquired; };`
- `struct SurfacePresentItem { SurfaceHandle surface; uint64_t acquireSerial = 0; };`
- `struct RenderBackendInit { uint32_t inflightFrames = 2; uint32_t maxRecordingsPerSlot = 256; uint32_t resourceDescriptors = 1024; uint32_t samplerDescriptors = 128; uint32_t descriptorSets = 256; uint32_t renderTargets = 256; uint64_t uploadPageBytes = 4ull * 1024 * 1024; uint64_t maxUploadBytes = 128ull * 1024 * 1024; uint32_t trackedResources = 2048; uint32_t trackedImageSubresources = MAX_FRAME_IMAGE_SUBRESOURCES; bool gpuProfiling = false; TransientAliasingMode transientAliasingMode = TransientAliasingMode::HEAP; };`
- `struct TrackedBufferStateSnapshot { CopyBufferState accepted = CopyBufferState::COMMON; CopyBufferState completed = CopyBufferState::COMMON; uint64_t acceptedSerial = 0; uint64_t completedSerial = 0; };`
- `struct TrackedImageStateSnapshot { ImageBoundaryState accepted; ImageBoundaryState completed; ImageContentSnapshot acceptedContents; ImageContentSnapshot completedContents; uint64_t acceptedSerial = 0; uint64_t completedSerial = 0; };`
- `using BeginBackendSlotResult = std::variant<FrameError, FrameBusy, BackendFrameSlot>;`
- `CompiledFrameIdentity { BackendFrameSlot slot; uint64_t graphId = 0; uint64_t planId = 0; }`, `EncodingTicket { CompiledFrameIdentity frame; uint64_t sessionId = 0; }`, `SubmissionToken { BackendFrameSlot slot; uint64_t serial = 0; }`, `FrameCompletion { SubmissionToken token; FrameCompletionStatus status; FrameError error; FrameGpuProfileResult gpuProfile; FrameGraphTelemetry telemetry; }`.

### `aurora/backend/IRenderBackend.h` & `aurora/rhi/Device.h`
- `Device::CreateRenderBackend(const RenderBackendInit &init = {})` returns `std::variant<FrameError, std::unique_ptr<IRenderBackend>>` (replaces `Device::CreateFrameContext`).
- `IRenderBackend` pure-virtual contract:
  - Identity/Capabilities: `GetAPI()`, `GetAdapterInfo()`, `GetCapabilities()`, `GetDeviceEpoch()`, `GetFormatFeatureFlags(PixelFormat)`.
  - Resources: `CreateBuffer`/`DestroyBuffer`/`WriteHostBuffer(BufferHandle, uint64_t offset, std::span<const std::byte>) -> FrameOperationResult`, `CreateImage`/`DestroyImage`, `CreateSampler`/`DestroySampler`, `CreateShader`/`DestroyShader`.
  - Pure-CPU Metadata Queries: `GetBufferDesc(BufferHandle) const noexcept -> std::optional<BackendBufferDesc>`, `GetImageDesc(ImageHandle) const noexcept -> std::optional<BackendImageDesc>`, `GetSamplerDesc(SamplerHandle) const noexcept -> std::optional<BackendSamplerDesc>`, `GetShaderReflection(ShaderHandle) const noexcept -> std::shared_ptr<const ShaderReflection>`, `GetShaderParameterTable(ShaderHandle) const noexcept -> std::shared_ptr<const ShaderParameterTable>`.
  - Surface Lifecycle: `CreateSurface`, `QuerySurface(SurfaceHandle) -> SurfaceQueryResult`, `AcquireSurface(SurfaceHandle, uint64_t timeoutNs = 1000000) -> SurfaceAcquireResult`, `AbandonSurface(SurfaceHandle, uint64_t acquireSerial) -> FrameOperationResult`, `ResizeSurface`, `DestroySurface`.
  - Bindless: `RegisterBindlessImage(ImageHandle, BindlessResourceKind)`, `RegisterBindlessBuffer(BufferHandle, BindlessResourceKind, uint64_t offset = 0, uint64_t range = 0)`, `RegisterBindlessSampler(SamplerHandle)`, `UnregisterBindless(BindlessHandle)`.
  - Boundary Tracking: `TrackBuffer(BufferHandle, CopyBufferState)`, `TrackImage(ImageHandle, ImageBoundaryState)`, `GetBufferState(BufferHandle) -> std::variant<FrameError, TrackedBufferStateSnapshot>`, `GetImageState(ImageHandle) -> std::variant<FrameError, TrackedImageStateSnapshot>`, `UntrackBuffer(BufferHandle)`, `UntrackImage(ImageHandle)`.
  - N-Slot Frame & Upload Arena: `BeginFrameSlot() -> BeginBackendSlotResult`, `AllocateFrameUpload(BackendFrameSlot, uint64_t size, uint64_t alignment = 256) -> std::variant<FrameError, BackendUploadSlice>`, `DiscardFrameSlot(BackendFrameSlot) -> FrameOperationResult`.
  - Compile / Encode / Submit / Convenience Execute: `CompileFrame(BackendFrameSlot, std::shared_ptr<const FrozenFrameGraph>) -> FrameCompileResult`, `DispatchEncode(std::unique_ptr<BackendCompiledFrame> &, ThreadPool *framePool = nullptr) -> FrameDispatchResult`, `TryCollectEncode(const EncodingTicket &) -> FrameCollectResult`, `CancelEncode(const EncodingTicket &) -> FrameOperationResult`, `SubmitFrame(std::unique_ptr<RecordedFrame> &, std::span<const SurfacePresentItem> presents = {}, std::span<const ReadbackRequest> readbacks = {}) -> FrameSubmitResult`, `ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &, std::span<const ReadbackRequest> readbacks = {}) -> std::variant<FrameError, uint64_t>`.
  - Uploads, Completion & Switches: `SubmitUploadBatch(const StreamingUploadBatch &) -> std::variant<FrameError, uint64_t>`, `PollCompletedFrames(std::span<FrameCompletion>) -> size_t`, `PollCompletedSerial() -> uint64_t`, `ConsumeCompletedReadbacks() -> std::vector<CompletedReadback>`, `SetWakeupCallback(std::function<void()>)`, `SetGpuProfilingEnabled(bool) -> bool`, `IsGpuProfilingEnabled() const -> bool`, `SetTransientAliasingMode(TransientAliasingMode) -> bool`, `GetTransientAliasingMode() const -> TransientAliasingMode`, `WaitIdle()`.

### `aurora/rdg/FrozenFrameGraph.h` & `aurora/rdg/FrameBindings.h` (Pure-Handle, Zero Native Pointers)
- `FrameGraphBuffer`: `BufferHandle buffer; BufferUsageFlags usage; uint64_t size = 0; CopyBufferState initial; CopyBufferState final; bool initialized = false; std::optional<Buffer::Descriptor> transient; std::vector<BufferContentRange> initializedRanges;`.
- `FrameGraphImage`: `ImageHandle image; SurfaceHandle surface; uint64_t surfaceAcquireSerial = 0; Image::Descriptor descriptor; ImageBoundaryState initial; ImageBoundaryState final; bool initialized = false; bool transient = false; std::vector<ImageSubRange> initializedRanges; std::vector<ImageContentRegion> initializedRegions; ImageContentSnapshot initializedContents;`.
- `GraphShaderMetadata { ShaderHandle handle; std::shared_ptr<const ShaderReflection> reflection; }`, `GraphSamplerMetadata { SamplerHandle handle; BackendSamplerDesc desc; }`.
- `FrameBindingGroupData::layoutOwner` is `ShaderHandle`; `FrameGroupSamplerBinding::sampler` and `RasterSamplerBinding::sampler` are `SamplerHandle`; `RasterDraw::shader` and `FrameComputePass::shader` are `ShaderHandle`.
- `FrameGraphData` carries `std::vector<GraphShaderMetadata> shaders; std::vector<GraphSamplerMetadata> samplers;` with `const ShaderReflection *FindShaderReflection(ShaderHandle) const noexcept` and `const BackendSamplerDesc *FindSamplerDesc(SamplerHandle) const noexcept`.
- Helper signatures:
  - `FrameOperationResult SetRasterBindings(RasterDraw &, const ShaderReflection &, RasterBindingDraft);`
  - `std::variant<FrameError, FrameBindingGroupUse> FreezeRasterBindingGroup(ShaderHandle, const ShaderReflection &, uint32_t set, RasterBindingDraft);`
  - `FrameOperationResult SetComputeBindings(FrameComputePass &, ComputeBindingDraft);`
  - `std::optional<FrameError> ValidateBindingGroups(ShaderHandle, const FrameBindingGroups &) noexcept;`
  - `std::vector<uint32_t> ResolveComputeDynamicOffsets(const FrameComputePass &, const ShaderReflection &, uint32_t set);`
  - `std::optional<FrameError> ValidateFrameFormatFeatures(const FrameGraphData &, const FrameGraphAnalysis &, const std::function<PixelFormatFeatureFlags(PixelFormat)> &) noexcept;` (pure CPU via `GraphSamplerMetadata`).

## Stage 2 Exact Public C++ ABI Contract

Both Test Author and Implementer share this exact C++20 contract under `namespace sky::aurora` (zero `throw`/`try`/`catch`, zero `dynamic_cast`, exclusive `END` sentinels):

### L0 `aurora/resource/MeshBuilder.h` (`Aurora.ResourceData.Static` — Zero GPU, Zero `Framework`)
- `struct MeshSubMeshRange { uint32_t firstIndex = 0; uint32_t indexCount = 0; uint32_t vertexOffset = 0; uint32_t materialSlot = 0; bool operator==(const MeshSubMeshRange &) const = default; };`
- `struct MeshLodDesc { uint32_t indexOffset = 0; uint32_t indexCount = 0; IndexType indexType = IndexType::U32; float screenSizeThreshold = 0.f; std::vector<MeshSubMeshRange> subMeshes; bool operator==(const MeshLodDesc &) const = default; };`
- `struct MeshGeometryData { uint32_t vertexCount = 0; uint32_t vertexStride = 0; VertexSemanticMask semanticMask; std::vector<RasterVertexAttribute> attributes; std::vector<uint8_t> vertexBytes; std::vector<uint8_t> indexBytes; IndexType indexType = IndexType::U32; std::vector<MeshLodDesc> lods; AABB bounds; bool IsValid() const noexcept; RenderMeshData ToRenderMeshData() const; };`
- `class MeshBuilder final`:
  - `MeshBuilder &SetPositions(std::span<const Vector3>);`
  - `MeshBuilder &SetNormals(std::span<const Vector3>);`
  - `MeshBuilder &SetTangents(std::span<const Vector4>);`
  - `MeshBuilder &SetUV0(std::span<const Vector2>);` / `SetUV1` / `SetUV2` / `SetUV3`
  - `MeshBuilder &SetColors(std::span<const Vector4>);`
  - `MeshBuilder &SetSkinWeights(std::span<const std::array<uint8_t, 4>> joints, std::span<const Vector4> weights);`
  - `MeshBuilder &SetIndices(std::span<const uint32_t>);` / `SetIndices(std::span<const uint16_t>);`
  - `MeshBuilder &AddSubMesh(uint32_t firstIndex, uint32_t indexCount, uint32_t vertexOffset = 0, uint32_t materialSlot = 0);`
  - `MeshBuilder &AddLod(std::span<const uint32_t> indices, float screenSizeThreshold, std::span<const MeshSubMeshRange> subMeshes = {});`
  - `std::variant<FrameError, MeshGeometryData> Build() const noexcept;`
  - `static std::variant<FrameError, MeshGeometryData> FromStreams(const sky::GeometryStreams &streams) noexcept;`
- Invariants: rejects empty positions, non-finite floats (`NaN`/`Inf`), mismatched attribute vertex counts, empty/out-of-range indices, out-of-range submesh spans, non-finite/negative/non-descending LOD thresholds (matching `LodGroup.h`: LOD 0 implicit `1.0f`, added LODs strictly descending in `[0.f, prevThreshold)`, e.g. `0.5f > 0.2f > 0.05f`); auto-selects `IndexType::U16` when `vertexCount <= 65535u` and all indices fit in `uint16_t`, else `IndexType::U32`; aligns vertex stride and LOD index byte offsets to 4 bytes; computes tight local `AABB`.

### L2 Demoted Zero-`Framework` Infrastructure (`Aurora.Core.Static`)
- `<aurora/renderer/RenderContributorRegistry.h>`: owns `namespace BuiltinRenderFeatureIndex { constexpr uint32_t RUNTIME_SCENE = 0; constexpr uint32_t EDITOR_UI = 0; constexpr uint32_t EDITOR_SCENE = 1; constexpr uint32_t FIRST_DYNAMIC_CONTRIBUTOR = 16; }` and `class RenderContributorRegistry : public Singleton<RenderContributorRegistry>`.
- `<aurora/renderer/SceneExtensionRetirementQueue.h>`: `class SceneExtensionRetirementQueue : public Singleton<SceneExtensionRetirementQueue>`.
- `<aurora/renderer/SceneEntityIdAllocator.h>`: `class SceneEntityIdAllocator`.
- `<aurora/shader/ShaderCacheHost.h>`: `ShaderCacheHostConfig`, `ParseShaderCacheHostArgs(std::span<const char *const> args, ShaderCacheHostConfig &out)`, `ResolveDevelopmentShaderCacheDir(const ShaderCacheHostConfig &cfg, std::string_view platformCachePath = {})`, `ConfigureShaderCacheHost(...)`, `ShutdownShaderCacheHost()`.
- `<aurora/renderer/RendererHost.h>`:
  - `class ActiveRendererRegistry : public Singleton<ActiveRendererRegistry>` with `void Register(IRenderer *) noexcept`, `void Unregister(IRenderer * = nullptr) noexcept`, `IRenderer *GetActive() const noexcept`.
  - `void DrainRenderer(IRenderer &renderer, std::function<void()> pump = {});` (free function in `namespace sky::aurora`).
  - `struct RendererHostHooks { std::function<void(IRenderer &)> onPublish; std::function<void(IRenderer &)> onUnpublish; std::function<void()> pumpEvents; };`
  - `class RendererHost` with `explicit RendererHost(RendererHostHooks hooks = {})`, `Init(IRendererProvider &, const RendererInitInfo &)`, `Get()`, `Shutdown()` (zero `<framework/...>` includes).

### L2 Thin OOP/RAII Resource Proxies & `RenderResourceHost` (`Aurora.Core.Static` — Zero `Framework`)
- `<aurora/backend/BackendTypes.h>`: extend `ImageUploadSpan` with `bool preserveContents = false;` so partial sub-rectangle updates transition from `SHADER_READ_ONLY` -> `TRANSFER_DST` -> `SHADER_READ_ONLY` instead of `UNDEFINED`.
- `<aurora/renderer/RenderResourceProxies.h>` & `<aurora/renderer/RenderResourceHost.h>`:
  - `struct CpuSubMeshRange { uint32_t firstIndex = 0; uint32_t indexCount = 0; uint32_t vertexOffset = 0; uint32_t materialSlot = 0; bool operator==(const CpuSubMeshRange &) const = default; };`
  - `struct CpuPickableGeometry { std::vector<Vector3> positions; std::vector<uint32_t> indices; std::vector<CpuSubMeshRange> subMeshes; AABB bounds; };`
  - `struct DecodedImageMip { uint32_t mipLevel = 0; uint32_t arrayLayer = 0; Extent3D extent{1, 1, 1}; uint32_t rowPitch = 0; std::vector<uint8_t> bytes; };`
  - `struct DecodedTextureData { BackendImageDesc desc; std::vector<DecodedImageMip> mips; bool registerBindless = false; };`
  - `struct TextureSubRegionUpdate { Offset3D offset{}; Extent3D extent{}; uint32_t mipLevel = 0; uint32_t arrayLayer = 0; uint32_t rowPitch = 0; std::shared_ptr<const std::vector<uint8_t>> pixels; };`
  - `enum class ResourceOpKind : uint8_t { CREATE_MESH, UPDATE_MESH, HOT_RELOAD_MESH, RELEASE_MESH, SUBSCRIBE_CPU_GEOMETRY, UNSUBSCRIBE_CPU_GEOMETRY, CREATE_TEXTURE, UPDATE_TEXTURE_SUBREGION, HOT_RELOAD_TEXTURE, RELEASE_TEXTURE, CREATE_MATERIAL_TEMPLATE, HOT_RELOAD_MATERIAL_TEMPLATE, RELEASE_MATERIAL_TEMPLATE, CREATE_MATERIAL_INSTANCE, UPDATE_MATERIAL_OVERRIDE, RESET_MATERIAL_OVERRIDE, HOT_RELOAD_MATERIAL_INSTANCE, RELEASE_MATERIAL_INSTANCE, END };`
  - `struct ResourceOp` carrying `ResourceOpKind kind`, handle(s), `Uuid assetKey`, `uint64_t revision`, mesh/texture/material payload or async decode callback, `TextureSubRegionUpdate`, and override `(Name, ShaderDataValue / TextureResHandle)`.
  - `class RenderMesh`, `class RenderTexture`, `class RenderMaterial`, `class RenderMaterialInstance`:
    - Each holds ONLY `{ResourceHandle<Tag> handle; std::weak_ptr<RenderResourceHost> host;}` (zero `Device*`, zero blocking GPU calls).
    - Copy increments `hostRefCount` under host mutex (when host alive & not closed); move transfers ownership without refcount change; destructor locks `weak_ptr<RenderResourceHost>` safely (no-op if expired or closed), decrements `hostRefCount`, and enqueues `RELEASE_*` only when `hostRefCount` transitions 1 -> 0.
    - `RenderMesh`: `IsValid()`, `GetHandle()`, `Update(MeshGeometryData) -> FrameOperationResult`, `SubscribeCpuGeometry() -> FrameOperationResult`, `UnsubscribeCpuGeometry() -> FrameOperationResult`, `GetCpuGeometry() const -> std::shared_ptr<const CpuPickableGeometry>`.
    - `RenderTexture`: `IsValid()`, `GetHandle()`, `UpdateSubRegion(const TextureSubRegionUpdate &) -> FrameOperationResult`.
    - `RenderMaterial`: `IsValid()`, `GetHandle()`, `CreateInstance(Uuid assetKey = {}, uint64_t revision = 1) const -> RenderMaterialInstance`, `GetDefaultInstance() const -> RenderMaterialInstance`.
    - `RenderMaterialInstance`: `IsValid()`, `GetHandle()`, `GetTemplateHandle()`, `SetFloat(Name, float) -> FrameOperationResult`, `SetVector(Name, const Vector4 &) -> FrameOperationResult`, `SetInt(Name, int32_t) -> FrameOperationResult`, `SetMatrix(Name, const Matrix4 &) -> FrameOperationResult`, `SetTexture(Name, const RenderTexture &) -> FrameOperationResult`, `ResetOverride(Name) -> FrameOperationResult`.
  - `class RenderResourceHost : public std::enable_shared_from_this<RenderResourceHost>`:
    - `static std::shared_ptr<RenderResourceHost> Create();`
    - `RenderMesh CreateMesh(MeshGeometryData data, Uuid assetKey = {}, uint64_t revision = 1);`
    - `RenderTexture CreateTexture(DecodedTextureData data, Uuid assetKey = {}, uint64_t revision = 1);`
    - `RenderMaterial CreateMaterial(Uuid assetKey = {}, uint64_t revision = 1);`
    - `std::vector<ResourceOp> DrainPendingOps();`
    - `void Close() noexcept; bool IsClosed() const noexcept;`
    - `uint32_t GetHostRefCount(MeshResHandle) const noexcept;` (and overloads for `TextureResHandle`, `MaterialTemplateResHandle`, `MaterialInstanceResHandle`)
    - `uint32_t GetCpuGeometrySubscriberCount(MeshResHandle) const noexcept;`
    - `std::shared_ptr<const CpuPickableGeometry> GetCpuGeometry(MeshResHandle) const;`
    - `void PublishCpuGeometry(MeshResHandle, std::shared_ptr<const CpuPickableGeometry>);`
  - `IRenderer::GetResourceHost() -> std::shared_ptr<RenderResourceHost>` (auto-drains pending ops in `TrySubmit` without losing ops on `BUSY`).

### Unified `FrameOrchestrator`, `RenderResourceManager` & L4 `AssetResourceFeeder`
- Single unified `class FrameOrchestrator final` (`struct FrameOrchestratorInit`, `struct FrameOrchestratorTelemetry`) in `engine/aurora/core/src/renderer/FrameOrchestrator.h` (deleting `BackendFrameOrchestrator`, `RuntimeFrameOrchestrator`, `CpuRenderCoordinator`, `FrameGraphSession`, `ResourceCatalog`, `ResourceUploader`, `SceneGeometryCache`, `ResourceCpuReady`, `RenderImageFormat`, `RenderResourceState`; internal ECS `CpuSceneStore::RenderMesh` renamed to `SceneMeshComponent`):
  - `static std::variant<RendererError, std::unique_ptr<FrameOrchestrator>> Create(IRenderBackend &backend, const FrameOrchestratorInit &init = {});`
  - Methods: `TrySubmit`, `PollEvents`, `GetState`, `GetResourceHost() const noexcept -> std::shared_ptr<RenderResourceHost>`, `RequestCancelPrepare`, `RequestShutdown`, `Join`, `SetGpuProfilingEnabled(bool) noexcept -> bool`, `IsGpuProfilingEnabled() const noexcept -> bool`, `SetTransientAliasingMode(TransientAliasingMode) noexcept -> bool`, `GetTransientAliasingMode() const noexcept -> TransientAliasingMode`, `GetTelemetry() const noexcept -> FrameOrchestratorTelemetry`, `GetThreadSystem() noexcept -> RenderThreadSystem *`.
- `RenderResourceManager`: adds `void SetResourceHost(std::weak_ptr<RenderResourceHost> host) noexcept`, `FrameOperationResult UpdateTextureSubRegion(TextureResHandle, const TextureSubRegionUpdate &, uint64_t currentSubmitSerial)`, `FrameOperationResult SubscribeCpuGeometry(MeshResHandle)`, `FrameOperationResult UnsubscribeCpuGeometry(MeshResHandle)`, `std::shared_ptr<const CpuPickableGeometry> GetCpuGeometry(MeshResHandle) const`, and `FrameOperationResult ApplyResourceOps(std::span<const ResourceOp>, uint64_t currentSubmitSerial)`.
- L4 `<aurora/adaptor/renderer/AssetResourceFeeder.h>` (`Aurora.Adaptor.Static`, replacing deleted `SceneAssetSource.{h,cpp}`):
  - `class AssetResourceFeeder final` (also usable as `ISceneResourceSource` for `RenderSceneBridge`):
    - `explicit AssetResourceFeeder(std::shared_ptr<RenderResourceHost> host, ShaderResources shaders = {}, std::function<AssetPtr(const Uuid &)> loader = {}, std::shared_ptr<const SceneMaterialCapabilitySource> capabilities = {}, SceneMaterialCompilation compilation = SceneMaterialCompilation::Synchronous);`
    - `std::variant<RendererError, RenderMesh> AcquireMesh(const Uuid &assetId, const RendererInfo &info);`
    - `std::variant<RendererError, RenderTexture> AcquireTexture(const Uuid &assetId, const RendererInfo &info, SceneImageUsage usage = SceneImageUsage::MATERIAL);`
    - `std::variant<RendererError, RenderMaterial> AcquireMaterial(const Uuid &assetId, const RendererInfo &info);`
    - `std::variant<RendererError, RenderMaterialInstance> AcquireMaterialInstance(const Uuid &assetId, const RendererInfo &info);`
    - `void Invalidate(const Uuid &assetId);` (targeted single-UUID invalidation — preserves untouched sibling assets!)
    - `void Refresh();` (consumes `AssetManager::ConsumeProductChanges` and targeted watch events)
    - `uint64_t GetTrackedRevision(const Uuid &assetId) const noexcept;`
    - `size_t GetCachedMeshCount() const noexcept;` / `GetCachedTextureCount() const noexcept;` / `GetCachedMaterialCount() const noexcept;` / `GetCachedMaterialInstanceCount() const noexcept;`

## Stage 3 Exact Public C++ ABI Contract

Both Test Author and Implementer share this exact C++20 contract under `namespace sky::aurora` (zero `throw`/`try`/`catch`, zero `dynamic_cast`, exclusive `END` sentinels):

### L0 `aurora/resource/MaterialSchema.h` (`Aurora.ResourceData.Static` — Zero RHI Impl / Zero `Framework`)
- `enum class MaterialKeyKind : uint8_t { FIELD, TEXTURE, SAMPLER, OPTION, END };`
- `struct MaterialFieldLayout { Name name; ShaderDataType dataType = ShaderDataType::UNKNOWN; uint32_t byteOffset = 0; uint32_t byteSize = 0; uint32_t arrayCount = 1; bool operator==(const MaterialFieldLayout &) const = default; };`
- `struct MaterialTextureSlotDesc { Name name; uint32_t binding = 0; ShaderTextureType expectedType{}; FallbackTextureKind fallback = FallbackTextureKind::WHITE; uint32_t bindlessUniformOffset = UINT32_MAX; bool operator==(const MaterialTextureSlotDesc &) const = default; };`
- `struct MaterialSamplerSlotDesc { Name name; uint32_t binding = 0; ShaderSamplerType expectedType = ShaderSamplerType::REGULAR; uint32_t bindlessUniformOffset = UINT32_MAX; bool operator==(const MaterialSamplerSlotDesc &) const = default; };`
- `struct MaterialSet2Layout { uint64_t layoutFingerprint = 0; uint32_t uniformBinding = UINT32_MAX; uint32_t uniformByteSize = 0; std::vector<MaterialFieldLayout> fields; std::vector<MaterialTextureSlotDesc> textures; std::vector<MaterialSamplerSlotDesc> samplers; const MaterialFieldLayout *FindField(Name name) const noexcept; const MaterialTextureSlotDesc *FindTexture(Name name) const noexcept; const MaterialSamplerSlotDesc *FindSampler(Name name) const noexcept; bool operator==(const MaterialSet2Layout &) const = default; };`
  - `MaterialFieldLayout::name` stores canonical `<block>.<member>` (matching `MaterialKey::name`); `FindField(Name)` matches exact canonical name first and falls back to bare member suffix when `name` contains no `'.'` (unambiguous since Set 2 permits at most one UBO).
  - `fields` sorted by `(byteOffset, name)`, `textures` by `(binding, name)`, `samplers` by `(binding, name)`.
- `MaterialSchema` retains `kVersion = 1`, `std::vector<MaterialKey> keys;`, and adds `MaterialSet2Layout set2Layout;`.
- `bool BuildMaterialSet2Layout(const ShaderReflection &reflection, MaterialSet2Layout &out, std::string &error);` (pure data over `reflection.declaredBlocks` / `reflection.declarations` — `MaterialSchema.cpp` moves to `Aurora.ResourceData.Static` with zero `Aurora.RHI.Static` dependency; `BuildMaterialSchema` populates `out.set2Layout` automatically).

### L0 `MaterialParamBlob`, `MaterialRenderState`, `SceneSurfaceFacts`, 48B `PreparedDrawItem` & 16B `SceneDrawPushConstants`
- `<aurora/renderer/RenderResourceHandles.h>`:
  - `struct MaterialParamTextureBinding { uint32_t binding = 0; TextureResHandle texture; FallbackTextureKind fallback = FallbackTextureKind::WHITE; uint32_t bindlessUniformOffset = UINT32_MAX; bool operator==(const MaterialParamTextureBinding &) const = default; };`
  - `struct MaterialParamSamplerBinding { uint32_t binding = 0; SamplerHandle sampler; uint32_t bindlessUniformOffset = UINT32_MAX; bool operator==(const MaterialParamSamplerBinding &) const = default; };`
  - `struct MaterialParamBlob { uint64_t layoutFingerprint = 0; uint64_t contentHash = 0; std::vector<uint8_t> uniformBytes; std::vector<MaterialParamTextureBinding> textures; std::vector<MaterialParamSamplerBinding> samplers; bool operator==(const MaterialParamBlob &) const = default; };`
  - `enum class SceneSurfaceCoverage : uint8_t { OPAQUE, MASKED, TRANSPARENT, END };`
  - `enum class SceneSurfaceCull : uint8_t { NONE, BACK, FRONT, END };`
  - `struct SceneSurfaceFacts { uint64_t revision = 0; bool positionsPreserved = false; bool standardDepth = false; bool counterClockwise = true; bool opaquePickable = false; bool giEligible = false; SceneSurfaceCoverage coverage = SceneSurfaceCoverage::OPAQUE; SceneSurfaceCull cull = SceneSurfaceCull::BACK; Vector3 giDiffuse{0.f, 0.f, 0.f}; Vector3 giEmissive{0.f, 0.f, 0.f}; bool operator==(const SceneSurfaceFacts &) const = default; };`
  - `inline constexpr uint32_t kMaterialParamSliceAlignment = 256u;`
  - `struct MaterialParamSlice { BufferHandle buffer; uint32_t offset = 0; uint32_t size = 0; uint32_t pageIndex = UINT32_MAX; constexpr bool IsValid() const noexcept { return buffer.IsValid() && size > 0; } bool operator==(const MaterialParamSlice &) const = default; };`
  - `RenderResourceTelemetry` adds `uint32_t materialParamPages = 0; uint64_t materialParamBytesUploaded = 0;`.
- `<aurora/renderer/RenderRasterData.h>`:
  - `struct MaterialRenderState { BlendState blend; RasterDepthState depth; CullingModeFlags cullMode = CullModeFlagBits::BACK; bool operator==(const MaterialRenderState &) const = default; };`
- `<aurora/renderer/PreparedFrameTypes.h>`:
  - `enum PreparedDrawFlags : uint32_t { PREPARED_DRAW_NONE = 0, PREPARED_DRAW_SKINNED = 1u << 0, PREPARED_DRAW_INSTANCED = 1u << 1, PREPARED_DRAW_CAST_SHADOW = 1u << 2, PREPARED_DRAW_RECEIVE_SHADOW = 1u << 3, PREPARED_DRAW_ALPHA_MASKED = 1u << 4, PREPARED_DRAW_TRANSPARENT = 1u << 5, PREPARED_DRAW_MOTION_VALID = 1u << 6, PREPARED_DRAW_DEPTH_WRITE = 1u << 7, PREPARED_DRAW_SELECTED = 1u << 8 };`
  - `struct alignas(8) PreparedDrawItem { uint32_t entityIndex = 0; uint32_t entityGeneration = 0; MeshResHandle mesh; MaterialInstanceResHandle material; uint32_t subMeshIndex = 0; uint32_t lodIndex = 0; uint32_t objectIndex = 0; uint32_t auxIndex = UINT32_MAX; uint32_t drawFlags = 0; float sortDepth = 0.f; };` (`static_assert(sizeof(PreparedDrawItem) == 48 && std::is_trivially_copyable_v<PreparedDrawItem> && std::is_trivially_destructible_v<PreparedDrawItem>)`).
  - `inline constexpr uint32_t kDrawPushFlagReceiveShadow = 1u << 0; inline constexpr uint32_t kDrawPushFlagMotionValid = 1u << 1; inline constexpr uint32_t kDrawPushFlagSkinned = 1u << 2; inline constexpr uint32_t kDrawPushFlagInstanced = 1u << 3;`
  - `struct SceneDrawPushConstants { uint32_t objectIndex = 0; uint32_t materialParamOffset = 0; uint32_t auxOffset = 0; uint32_t flags = 0; bool operator==(const SceneDrawPushConstants &) const = default; };` (`static_assert(sizeof(SceneDrawPushConstants) == 16 && std::is_trivially_copyable_v<SceneDrawPushConstants>)`).

### L2 `aurora/renderer/MaterialBinder.h` & `RenderResourceManager` (`Aurora.Core.Static` — Zero `Framework`)
- `struct MaterialOverrideInput { std::vector<std::pair<Name, ShaderDataValue>> fields; std::vector<std::pair<Name, TextureResHandle>> textures; std::vector<std::pair<Name, SamplerHandle>> samplers; std::vector<std::string> optionOverrides; };`
- `struct MaterialBindOutput { MaterialParamBlob blob; SceneSurfaceFacts surfaceFacts; };`
- `class MaterialBinder final`:
  - `static std::variant<FrameError, MaterialParamBlob> PackDefaultBlob(const MaterialSet2Layout &layout, const MaterialOverrideInput &defaults = {}, const std::function<uint32_t(TextureResHandle)> &resolveBindlessTex = {}, const std::function<uint32_t(SamplerHandle)> &resolveBindlessSampler = {}) noexcept;`
  - `static std::variant<FrameError, MaterialBindOutput> PackInstance(const MaterialSchema &schema, const MaterialParamBlob &templateDefaultBlob, const MaterialOverrideInput &overrides, const MaterialRenderState &opaqueRenderState = {}, const std::function<uint32_t(TextureResHandle)> &resolveBindlessTex = {}, const std::function<uint32_t(SamplerHandle)> &resolveBindlessSampler = {}) noexcept;`
  - `static FrameOperationResult PatchScalarOverride(const MaterialSet2Layout &layout, MaterialParamBlob &blob, Name fieldName, const ShaderDataValue &value) noexcept;`
  - `static FrameOperationResult PatchTextureOverride(const MaterialSet2Layout &layout, MaterialParamBlob &blob, Name textureName, TextureResHandle texture, uint32_t bindlessIndex = UINT32_MAX) noexcept;`
  - `static FrameOperationResult ResetOverride(const MaterialSet2Layout &layout, const MaterialParamBlob &templateDefaultBlob, MaterialParamBlob &blob, Name paramName) noexcept;`
  - `static bool PatchBindlessTextureIndex(MaterialParamBlob &blob, TextureResHandle texture, uint32_t newBindlessIndex) noexcept;`
  - `static SceneSurfaceFacts ExtractSurfaceFacts(const MaterialSet2Layout &layout, const MaterialParamBlob &blob, const MaterialRenderState &opaqueRenderState, uint64_t revision = 1) noexcept;`
  - `static uint64_t ComputeContentHash(const MaterialParamBlob &blob) noexcept;`
- Invariants: rejects unknown field/texture/sampler names, mismatched `ShaderDataType`, layout fingerprint mismatch, and any non-empty `optionOverrides` (static shader option overrides forbidden on instances); computes deterministic `contentHash`; `ExtractSurfaceFacts` derives `cull` (`NONE`/`FRONT`/`BACK`), `standardDepth` (`depth.test && depth.write`), `coverage` (`blend.blendEn` -> `TRANSPARENT`, else `alphaCutoff > 0` or `surfaceFactors.w > 0` -> `MASKED`, else `OPAQUE`), `opaquePickable` (`coverage != TRANSPARENT && standardDepth`), `giDiffuse` (`clamp(albedo.rgb,0,1) * (1 - clamp(metallic,0,1))` from canonical `baseColorFactor`/`tint`/`albedo` + `surfaceFactors.y`/`surface.y`/`metallic`), `giEmissive` (`max(emissive.rgb,0)` from `emissiveFactor`/`emissive`), and `giEligible` purely from canonical material fields + render state without hardcoded shader paths.
- `RenderResourceManager` (private header `resource/RenderResourceManager.h`):
  - `MaterialTemplateSlot` stores `MaterialSchema schema;`, `MaterialParamBlob defaultBlob;`, `MaterialRenderState opaqueRenderState;`, `bool usesBindless = false;`, `MaterialInstanceResHandle defaultInstanceHandle;`, shared `variants` & `placeholderShader` (zero per-instance duplicate shader compilation).
  - `MaterialInstanceSlot` stores `templateHandle`, `params`, `surfaceFacts`, and 256B-aligned persistent `MaterialParamSlice paramSlice` backed by a paged GPU `MaterialParamBuffer` pool whose freed slices retire via `SerialRetirementQueue`.
  - Adds `RegisterMaterialTemplateLayout(MaterialTemplateResHandle, Uuid, uint64_t revision, MaterialSchema, MaterialParamBlob defaultBlob, MaterialRenderState opaqueRenderState, ShaderHandle placeholderShader, std::vector<MaterialVariantShaderEntry> variants, bool usesBindless = false, bool ownsShaders = true)`, `ApplyMaterialInstanceBlob(MaterialInstanceResHandle, Uuid, uint64_t revision, MaterialTemplateResHandle, MaterialParamBlob, SceneSurfaceFacts, uint64_t currentSubmitSerial)`, `UpdateMaterialInstanceOverride(MaterialInstanceResHandle, Name, std::optional<ShaderDataValue>, TextureResHandle, uint64_t currentSubmitSerial)`, `ResetMaterialInstanceOverride(MaterialInstanceResHandle, Name, uint64_t currentSubmitSerial)`, `DestroyMaterialInstance(MaterialInstanceResHandle, uint64_t retireAfterSerial = 0)`, and `ResolveCachedVertexInputs(MeshResHandle, ShaderHandle) -> std::variant<FrameError, std::span<const RasterVertexAttribute>>`.
  - Patches subscribed `MaterialInstanceSlot` `MaterialParamBuffer` slices in-place on texture Bindless residency/hot-reload/eviction and bumps `instanceSlot.bindingVersion`.

### L3 `MaterialBindingCache`, `SceneDynamicBatchUploader` & Set-3 Shared Shaders (`Aurora.Pipeline.Static`)
- `<aurora/pipeline/MaterialBindingCache.h>`:
  - `struct MaterialBindingQuery { ShaderHandle shader; MaterialInstanceResHandle instance; uint64_t instanceVersion = 0; uint64_t templateVersion = 0; uint64_t textureVersionHash = 0; bool usesBindless = false; GraphBufferHandle paramBuffer; uint32_t paramOffset = 0; uint32_t paramSize = 0; uint32_t uniformBinding = 0; std::span<const std::pair<uint32_t, GraphImageHandle>> textures; std::span<const std::pair<uint32_t, SamplerHandle>> samplers; };`
  - `class MaterialBindingCache final`:
    - `struct Stats { uint64_t hits = 0; uint64_t misses = 0; uint64_t bindlessBypasses = 0; uint64_t emptySetBypasses = 0; uint32_t cachedEntries = 0; };`
    - `void BeginFrame(uint64_t graphId, uint32_t deviceEpoch) noexcept;`
    - `void Reset() noexcept;` (clears all cached entries, graph/epoch state, and stats counters)
    - `std::variant<FrameError, FrameBindingGroupUse> Resolve(FrameGraphServices &services, const MaterialBindingQuery &query);`
    - `Stats GetStats() const noexcept;`
  - Filters entries to target shader's active Set-2 reflection; returns empty `FrameBindingGroupUse{}` cleanly for `usesBindless == true` or zero-Set-2 shaders (`placeholderShader`, depth-only `Shadow.slang`).
- `<aurora/pipeline/SceneDynamicBatchUploader.h>`:
  - `inline constexpr uint32_t kSceneObjectFloat4Stride = 10u;`
  - `struct alignas(16) SceneObjectGpuData { Matrix4 world = RenderIdentityMatrix(); Matrix4 prevWorld = RenderIdentityMatrix(); Vector4 boundsCenterRadius{0.f, 0.f, 0.f, 0.f}; uint32_t entityId = 0; uint32_t flags = 0; uint32_t materialParamOffset = 0; uint32_t auxOffset = 0; };` (`static_assert(sizeof(SceneObjectGpuData) == 160 && sizeof(SceneObjectGpuData) == kSceneObjectFloat4Stride * 16u && std::is_trivially_copyable_v<SceneObjectGpuData>)`).
  - `struct SceneDynamicBatchUploadResult { RasterBufferRange objectsRange; RasterBufferRange instancesRange; RasterBufferRange skinningRange; RasterBufferRange prevSkinningRange; RasterBufferRange prevInstancesRange; uint32_t objectCount = 0; uint32_t uniqueSkinUploads = 0; uint32_t uniqueInstanceUploads = 0; };`
  - `class SceneDynamicBatchUploader final`:
    - `void BeginFrame(uint64_t graphId) noexcept;`
    - `void Reset() noexcept;`
    - `uint32_t AppendObject(const SceneObjectGpuData &obj);`
    - `std::variant<FrameError, uint32_t> AppendSkinning(const std::shared_ptr<const RenderSkinningData> &skin, bool previous = false);`
    - `std::variant<FrameError, uint32_t> AppendInstances(const std::shared_ptr<const RenderInstanceData> &inst, bool previous = false);`
    - `std::variant<FrameError, SceneDynamicBatchUploadResult> Flush(FrameGraphServices &services);`
    - `std::variant<FrameError, FrameBindingGroupUse> BuildSet3Group(FrameGraphServices &services, ShaderHandle shader, const SceneDynamicBatchUploadResult &uploaded) const;`
  - Shared Set-3 header `SceneObjectBatch.h` (`gSceneObjects`, Set 3 binding 0 `StructuredBuffer<float4>`) + `aurora/materials/DrawPushConstants.slangh` (`[AuroraPushConstant] [[vk::push_constant]] ConstantBuffer<SceneDrawPushConstants> gDrawPush`, `register(b0, space5)` on DXIL), keeping bindings 2/3/5/6 (`gInstanceTransforms`, `gSkinningPalette`, `gPreviousPalette`, `gPreviousInstanceTransforms`) and deleting `SceneBatch.h`, `SceneSurfaceBatch.h`, and `MotionBatch.h`.
- Deletions: `PreparedRaster.{h,cpp}`, `SceneMaterialBindings.h`, `SceneMaterialSchemaRef`, `BindSceneMaterial`, `FrameComposer::parameterGroups`, `FrameGraphServices::ResolveDraws`, Set-2 `ShaderParameterTransaction` hot path, `ResolveSceneGiDiffuse`, `SceneBatch.{h,slangh}`, `SceneSurfaceBatch.{h,slangh}`, `MotionBatch.{h,slangh}`.

## Stage 4 Exact Public C++ ABI Contract

Both Test Author and Implementer share this exact C++20 contract under `namespace sky::aurora` (and `sky::editor`, `sky::terrain`, `sky::vegetation`, `sky::particle` where indicated; zero `throw`/`try`/`catch`, zero `dynamic_cast`, exclusive `END` sentinels):

### 4.1 Zero-Copy `ISceneExtensionSnapshot` Migration
- `editor/render/UiRenderFeature.h` (`sky::editor`):
  - `inline constexpr aurora::SceneExtensionTypeId kRenderUiSnapshotTypeId = aurora::MakeSceneExtensionTypeId("sky.editor.RenderUiSnapshot");`
  - `struct RenderUiSnapshot final : aurora::SceneExtensionSnapshot<RenderUiSnapshot, kRenderUiSnapshotTypeId>` (retains existing `output`, `vertices`, `indices`, `draws` fields).
  - `EncodeRenderUiSnapshot(Name feature, const RenderUiSnapshot &snapshot)` (and move overload `EncodeRenderUiSnapshot(Name feature, RenderUiSnapshot &&snapshot)`) sets `payload.snapshot = std::make_shared<const RenderUiSnapshot>(...)`, leaves `payload.bytes` empty, and populates deduplicated `payload.resources` + `payload.outputs`.
  - `UiRenderFeature::BuildFrame` reads `const RenderUiSnapshot &` immutably (never mutates `snapshot.vertices` or `snapshot.draws` in-place; transforms vertices into local/upload staging so repeated/retried frames see identical immutable snapshot contents).
- `aurora/pipeline/SceneRenderPipeline.h` / `SceneRenderFeature.h` / `ScenePostProcess.h` / `SceneHighlight.h` / `SceneDecal.h` / `TextureToScreenFeature.h`:
  - `TextureToScreenFeature.h` defines `TextureToScreenSnapshot final : SceneExtensionSnapshot<TextureToScreenSnapshot, MakeSceneExtensionTypeId("sky.aurora.TextureToScreenSnapshot")>`.
  - `SceneViewInput`, `ScenePostProcessInput`, `SceneHighlightInput`, `SceneDecalInput`, and `TextureToScreenInput` ALL populate `payload.snapshot` (`SceneViewSnapshot`, `ScenePostProcessSnapshot`, `SceneHighlightSnapshot`, `SceneDecalSnapshot`, `TextureToScreenSnapshot`) and leave `payload.bytes` empty (deleting `SceneInputWire`, `WirePostProcess`, `SceneHighlightRenderer::Header`, and `.bytes` decode fallbacks in these codecs).
  - `SceneViewInput` continues populating `payload.outputs` and non-empty environment `payload.resources`; `SceneHighlightInput` enforces the `<= 8192` entity cap cleanly in `ValidateSceneHighlightInput`.

### 4.2 Terrain, Vegetation, Particle, Preview, Overlay & Unified FOV-Aware LOD
- **Terrain & Vegetation Zero-Copy Decoders, Final-Tile/Cell Cleanup & Idle Heartbeat Omission**:
  - `<aurora/renderer/IRenderStageContributor.h>` (`IRenderStageContributor`): adds `virtual bool WantsBuildWithoutPayload(ViewportId output) const noexcept { (void)output; return false; }`; `SceneRenderPipeline::DispatchStageContributors` dispatches `OnBuildStage(stage, ctx, stageView, emptyPayload)` when no payload matched `(contributor->GetName(), view.view.output)` and `contributor->WantsBuildWithoutPayload(view.view.output)` is `true`.
  - `terrain/adaptor/TerrainRenderFeature.h`:
    - `std::variant<aurora::RendererError, const TerrainRenderSnapshot *> DecodeTerrainRenderPayload(const aurora::FrameExtensionPayload &payload);` (returns non-owning pointer directly into `payload.snapshot`, zero deep copy; removes legacy `EncodeTerrainRenderPayload` and `.bytes` decoding).
    - `TerrainRenderSource::Append` emits a delta payload whenever `newSession || needsFullSync || sentRevision < latestRevision || !pendingAdded.empty() || !pendingRemoved.empty() || !boundViewports.contains(view.output)` — specifically STILL emitting removal deltas when `resident.empty() && !pendingRemoved.empty()` (fixing the final-tile GPU leak!), and omitting payloads (`extensions` stays empty) on steady-state idle frames when nothing changed and viewport is already bound (`TerrainRenderFeature::WantsBuildWithoutPayload` keeps resident terrain rendering cleanly!).
  - `vegetation/adaptor/VegetationRenderFeature.h`:
    - `std::variant<aurora::RendererError, const VegetationRenderSnapshot *> DecodeVegetationRenderPayload(const aurora::FrameExtensionPayload &payload);` (non-owning pointer, zero deep copy; removes legacy `EncodeVegetationRenderPayload` and `.bytes` decoding).
    - `VegetationRenderSource::Append` obeys the exact same final-cell cleanup (`resident.empty() && pendingRemoved.empty()` guard) and omits redundant idle heartbeats while `VegetationRenderFeature` reads `timeSeconds` from `context.GetInputs().prepared->timeSeconds` and returns `true` from `WantsBuildWithoutPayload(output)` while resident cells > 0.
  - Deletions: `TerrainRenderAdaptor.{h,cpp}`, `TerrainRenderAdaptorTest.cpp`, `VegetationAuroraAdaptor.{h,cpp}`, `VegetationAuroraAdaptorTest.cpp`.
- **Particle (`particle/render/ParticleRenderPayload.h` & `ParticleRenderFeature.h`)**:
  - `ParticleRenderMesh::vertices` and `ParticleFrameSnapshot::RendererEntry::meshVertices` use `std::shared_ptr<const std::vector<Vector4>>` (zero deep copy between `ParticleRenderSource` cache, `ParticleRenderMesh`, and `ParticleFrameSnapshot`).
  - `ParticleRenderSource` uses mesh-only `ISceneResourceSource::ResolveMeshGeometry(meshId, info)` (zero material/shader compilation!) + `RenderMesh::SubscribeCpuGeometry()` (with `RenderResourceHost::SubscribeCpuGeometry()` ensuring CPU geometry is immediately available when a mesh has a loader/geometry so frame-1 mesh emitters succeed without waiting a frame), and clears `meshCache` strictly BEFORE `BuildAdditions` on `newSession`.
- **`EditorPreviewSessions` & `SceneOverlayRegistry`**:
  - Delete `std::span<Actor *const> extraActors = {}` parameter from `RenderSceneBridge::Append` (and delete `extraActorMeshResources`/`lastHasExtraActors` full-world resync triggers).
  - `EditorPreviewSessions` owns persistent studio props (`ground`, `keyLight`, `fillLight`) in a per-session persistent `studioWorld` bridged incrementally via a secondary `RenderSceneBridge` sharing `SceneId` and `std::shared_ptr<SceneEntityIdAllocator>` (passing empty `outputs` so zero duplicate `SceneViewInput`s are emitted and caller `input.world` remains untouched).
  - `SceneOverlayRegistry` tracks the owning `std::shared_ptr<aurora::SceneEntityIdAllocator>` per entry and recycles every released `RenderEntityId` back via `allocator->Release(entity)` on `EntityDestroyed` (or immediately on retirement/scene-change/teardown when never created or already destroyed).
- **Unified FOV-Aware LOD (`<aurora/renderer/RenderCommands.h>`, `RenderSceneBridge`, `ScenePrepareScheduler`)**:
  - `struct RenderMeshLodEntry { RenderResourceBinding mesh; RenderResourceBinding material; uint32_t subMesh = 0; uint32_t lodIndex = 0; float screenSizeThreshold = 0.f; MeshResHandle meshHandle; MaterialInstanceResHandle materialHandle; bool operator==(const RenderMeshLodEntry &) const; };`
  - `RenderMeshDesc` adds `std::vector<RenderMeshLodEntry> lodChain;` (optional; descending `screenSizeThreshold` matching `LodGroup::SelectLod`).
  - `RenderSceneBridge` emits ONE render entity per submesh/part for `LodGroupComponent` actors with `RenderMeshDesc::lodChain` populated (zero N-entity fan-out and zero FOV-unaware `minDrawDistance`/`maxDrawDistance` bands); `SceneMeshConversion` converts `MeshAssetData::extraLods` distances into consistent strictly-descending physical `screenSizeThreshold` values on `MeshBuilder::AddLod`.
  - `PreparedScene` / `ScenePrepareScheduler` evaluates `LodGroup::CalculateScreenSize(worldSphere, viewOrigin, view.projection)` and selects the coarsest level where `threshold >= screenSize` (defaulting to 0) uniformly for both entity `lodChain` and single-mesh `MeshResourceSlot::lods` (`screenSizeThreshold`), so narrower FOV selects finer LOD at identical world distance while still honoring explicit `minDrawDistance`/`maxDrawDistance` culling.

### 4.3 Three-Header `Aurora.WorldBridge.Interface` & Pure L2/L3 Plugin Decoupling
- New headers-only CMake `INTERFACE` target `Aurora.WorldBridge.Interface` under `engine/aurora/world_bridge/` (isolated `INTERFACE_INCLUDE_DIRECTORIES` exposing ONLY the 3 headers at preserved include paths):
  1. `<aurora/adaptor/renderer/ISceneRenderExtensionSource.h>` (also owning zero-`Framework` `ISceneResourceSource` + `struct SceneMeshGeometryHandle { RenderMesh mesh; uint64_t revision = 0; };` + `virtual std::variant<std::monostate, RendererError, SceneMeshGeometryHandle> ResolveMeshGeometry(const Uuid &mesh, RendererInfo info)`)
  2. `<aurora/adaptor/renderer/ISceneLightInputProvider.h>`
  3. `<aurora/adaptor/renderer/SceneRenderExtensionSourceRegistry.h>` (`sky::Singleton<SceneRenderExtensionSourceRegistry>`)
- `Aurora.WorldBridge.Interface` links ONLY `Aurora.Renderer.Interface` + `Core` (zero `Framework`, zero `Aurora.Adaptor.Static`). `Aurora.Adaptor.Static` links `PUBLIC Aurora.WorldBridge.Interface`.
- Remove unused `Framework` link from `engine/terrain` and `engine/vegetation`.
- Pure L2/L3 `*RenderFeature` static targets (ZERO direct or transitive `Framework` or `Aurora.Adaptor.Static` dependency):
  - `Weather.Render.Static`, `Particle.RenderFeature.Static`, `Terrain.RenderFeature.Static`, `Vegetation.RenderFeature.Static`, `UiRenderFeature.Static`.
- World-reading plugin `*RenderSource`/module targets (`Terrain.Adaptor`/`Terrain.AuroraRender`, `Vegetation.Adaptor`/`Vegetation.AuroraRender`, `Particle.Render.Static`/`Particle.Render`, `Weather.RenderAdaptor.Static`/`Weather.Render`) link ONLY their `*.RenderFeature.Static`, `Aurora.WorldBridge.Interface`, and `Framework` (**ZERO `Aurora.Adaptor.Static`**; `CelestialLightComponent.cpp` checks `"DirectLightComponent"` via `SerializationContext::Get()->FindType` instead of `#include <aurora/adaptor/components/DirectLightComponent.h>`).
- `python/tests/test_aurora_configuration.py` updated and extended to assert all L0/L2/L3/`Aurora.WorldBridge.Interface`/pure `*RenderFeature`/`JoltPhysics.Render.Static`/`ShaderCookTool` CMake dependency boundaries and deletion of legacy adaptors.

