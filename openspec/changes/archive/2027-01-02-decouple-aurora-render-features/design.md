# Design: Decouple External Aurora Render Features & Govern Water Render Layer

## Context

Aurora's target layering is:
- **L0**: `Aurora.Renderer.Interface` (headers-only), `Aurora.ResourceData.Static` (pure CPU data/math, zero GPU/Framework).
- **L2**: `Aurora.Core.Static` (`FrameOrchestrator`, `FrameComposer`, `RenderResourceManager`, `RenderResourceHost`, shader technique compilation, L2 helpers).
- **L3**: `Aurora.Pipeline.Static` (`SceneRenderPipeline`, internal `SceneBlackboard`, built-in stages).
- **L4**: `Aurora.WorldBridge.Interface` (headers-only bridge for World-reading `*RenderSource` adapters), `Aurora.Adaptor.Static` (`AssetResourceFeeder`, `RenderSceneBridge`, `RenderHostDriver`).

Currently, all 5 external render features link `Aurora.Pipeline.Static` only to read `SceneBlackboard` / `SceneMedium`, and `Water.RenderAdaptor.Static` + `RecastNavigation.Render.Static` link full `Aurora.Adaptor.Static`. This change enforces strict L2/WorldBridge contracts with zero new CMake targets.

## Goals / Non-Goals

- **Goals**:
  1. Sever all 5 external render features from `Aurora.Pipeline.Static` and enforce via CMake transitive link-closure tests.
  2. Sever `Water.RenderAdaptor.Static` and `RecastNavigation.Render.Static` from `Aurora.Adaptor.Static` onto `Aurora.WorldBridge.Interface`.
  3. Collapse `ISceneRenderExtension` + `IRenderStageContributor` into a single `IRenderStageContributor` contract with direct `FrameOrchestrator` lifecycle dispatch.
  4. Extract `StagedPersistentBuffer`, `PrepareShaderBatch`, `ViewportWorldBindingTracker`, and `SceneExtensionSessionHelper`.
  5. Migrate `WaterRenderFeature` to zero-copy `WaterFrameSnapshot` + `IRenderStageContributor` + `StagedPersistentBuffer`, eliminating `customMeshMutex`, fixing the GPU discard bug, replacing `Fetch(Name)` with `Fetch(slot)`, and decomposing into 4 cohesive internal files.
- **Non-Goals**:
  - Do not introduce new CMake targets.
  - Do not alter `WaterArchive` v5, `WaterSessionSyncState`, `WaterHiZ.slang` (5-mip), half-res `"water.scene.copy"`, or TBDR `FrameSubpassChain`.
  - Do not remove `FrameFeaturePrepareContext::CreatePersistentBuffer`/`DestroyPersistentBuffer` or `FrameGraphDeclarations::ImportBuffer` yet (still used by `GpuParticleSimulator`'s GPU-written ping-pong `PooledBuffer` growth-migration pools); only retire `WritePersistentBuffer` and `GetBufferDesc`.

---

## Exact Public & Internal API Contract

All Blind Tests and Wave Implementers MUST adhere strictly to the exact paths, namespaces, types, signatures, and invariants below.

### 1. L0/L2 SceneMedium Promotion (`Aurora.Renderer.Interface` + `Aurora.ResourceData.Static`)

- **Moved files** (removed from `engine/aurora/pipeline/`):
  - `engine/aurora/core/include/aurora/renderer/SceneMediumLayout.h` (identical `constexpr` constants: `SCENE_MEDIUM_VECTOR_COUNT`, etc.).
  - `engine/aurora/core/include/aurora/renderer/SceneMedium.h` (includes `<aurora/renderer/SceneMediumLayout.h>`, `<aurora/renderer/IRenderStageContributor.h>`).
  - `engine/aurora/core/src/renderer/SceneMedium.cpp` (compiled into `Aurora.ResourceData.Static` in `engine/aurora/core/CMakeLists.txt`).
- **Shader export compatibility**:
  - `engine/aurora/resources.json` updates the `SceneMediumLayout.h` export to the single canonical entry:
    `{"source": "core/include/aurora/renderer/SceneMediumLayout.h", "include": "aurora/renderer/SceneMediumLayout.h"}`
    (generating `aurora/renderer/SceneMediumLayout.slangh`, removing the old `aurora/pipeline/SceneMediumLayout.slangh`, and updating `engine/aurora/assets/shaders/aurora/MediumParameters.slang` to `#include <aurora/renderer/SceneMediumLayout.slangh>` so Slang never encounters duplicate constant definitions).
- **Updated provider helper in `<aurora/renderer/SceneMedium.h>`**:
  ```cpp
  inline const ISceneMediumProvider *AsSceneMediumProvider(const IRenderStageContributor &contributor) noexcept
  {
      return static_cast<const ISceneMediumProvider *>(contributor.QueryExtensionInterface(SCENE_MEDIUM_PROVIDER_INTERFACE));
  }
  ```
- **No forwarding headers left in `engine/aurora/pipeline/include/aurora/pipeline/`**: All C++ callers include `<aurora/renderer/SceneMedium.h>` and `<aurora/renderer/SceneMediumLayout.h>`.

### 2. Unified `IRenderStageContributor` & Strongly Typed `SceneStageViewContext`

- **Removed symbols**:
  - `ISceneRenderExtension` (removed from `IRenderFeature.h`).
  - `SceneRenderStageContext` (removed from `IRenderFeature.h`).
  - `BlackboardFromStageContext` (removed from `SceneBlackboard.h`).
  - `SceneStageViewContext::blackboard` (`void *`, removed).
- **Updated ownership types**:
  - `PreparedFrameTypes.h`: `SceneRenderExtensionInput::extension` is `std::shared_ptr<IRenderStageContributor>`.
  - `RenderCommands.h`: `RegisterSceneExtension::extension` is `std::shared_ptr<IRenderStageContributor>`.
- **New L2 shared view structs in `engine/aurora/core/include/aurora/renderer/IRenderStageContributor.h`** (namespace `sky::aurora`):
  ```cpp
  struct SceneStageMediumView {
      const SceneHeightFog         *medium = nullptr; // Non-owning pointer valid during OnBuildStage only.
      SceneMediumLightingResources  lighting{};
      SceneMediumRenderQuality      quality{};
  };

  struct SceneStageShadowView {
      GraphImageHandle       atlas{};
      uint32_t               resolution   = 0u;
      uint32_t               cascadeCount = 0u;
      std::array<Matrix4, 4> cascadeProjections{};
  };

  struct ScenePrimaryDirectionalLight {
      Vector3 directionToLight{0.f, 1.f, 0.f}; // Unit vector pointing toward the directional light.
      Vector3 color{1.f, 1.f, 1.f};
      float   intensity = 0.f;                 // Pre-scaled by 1 / PHYSICAL_LUMINANCE_SCALE when PHOTOMETRIC.
      bool    valid     = false;               // True when directionToLight is resolved from view lights or medium.
  };

  ScenePrimaryDirectionalLight ResolvePrimaryDirectionalLight(const PreparedViewData &view,
                                                              const SceneHeightFog   *medium = nullptr) noexcept;

  class SceneStageSlotTable {
  public:
      template <class T>
      void Set(SceneExtensionTypeId typeId, std::shared_ptr<T> value)
      {
          if (typeId == 0u) {
              return;
          }
          std::shared_ptr<const void> erased = std::move(value);
          for (auto &slot : slots) {
              if (slot.typeId == typeId) {
                  slot.data = std::move(erased);
                  return;
              }
          }
          slots.push_back({typeId, std::move(erased)});
      }

      template <class T>
      std::shared_ptr<const T> Get(SceneExtensionTypeId typeId) const noexcept
      {
          if (typeId == 0u) {
              return {};
          }
          for (const auto &slot : slots) {
              if (slot.typeId == typeId) {
                  return std::static_pointer_cast<const T>(slot.data);
              }
          }
          return {};
      }

      void Clear() noexcept { slots.clear(); }

  private:
      struct Entry {
          SceneExtensionTypeId        typeId = 0u;
          std::shared_ptr<const void> data;
      };
      std::vector<Entry> slots;
  };
  ```
  - **`ResolvePrimaryDirectionalLight` exact rules** (implemented in `Aurora.ResourceData.Static` in `SceneMedium.cpp` or inline in `SceneMedium.h`):
    1. Scan `view.lights` in order; pick the first entry with `kind == RenderLightKind::DIRECTIONAL && std::isfinite(intensity) && intensity > 0.f` and finite direction with length `> 1e-4f`. Set `directionToLight = Normalize(-light.direction)`, `color = light.color`, `scale = (light.unit == RenderLightUnit::PHOTOMETRIC) ? (1.f / PHYSICAL_LUMINANCE_SCALE) : 1.f`, `intensity = std::max(0.f, light.intensity * scale)`, `valid = true`.
    2. Else if `medium != nullptr` and `medium->volume.sunDirection` is finite with length `> 1e-4f`: set `directionToLight = Normalize(medium->volume.sunDirection)`, `valid = true`; compute `peak = std::max({r.x, r.y, r.z})` for `r = medium->volume.sunRadiance`; if `std::isfinite(peak) && peak > 1e-4f`, set `color = {r.x / peak, r.y / peak, r.z / peak}` and `intensity = peak`; otherwise `color = {1.f, 1.f, 1.f}`, `intensity = 0.f`.
    3. Else return default `{valid = false, intensity = 0.f}`.
- **`SceneStageViewContext` fields**:
  ```cpp
  struct SceneStageViewContext {
      const PreparedViewData       &view;
      GraphImageHandle              color{};
      GraphImageHandle              depth{};
      GraphImageHandle              stableDepth{};
      GraphImageHandle              temporalResponse{};
      GraphImageHandle              hiZ{};
      Extent2D                      extent{};
      Extent2D                      hiZExtent{};
      uint32_t                      hiZMipCount            = 0u;
      Matrix4                       sceneToLogical         = RenderIdentityMatrix();
      Matrix4                       logicalToClip          = RenderIdentityMatrix();
      Matrix4                       jitteredViewProjection = RenderIdentityMatrix();
      Matrix4                       stableViewProjection   = RenderIdentityMatrix();
      bool                          reverseDepth           = false;
      bool                          tsaaActive             = false;
      bool                          tbdrSkipDepthPrepass   = false;
      SceneStageMediumView          medium{};
      SceneStageShadowView          shadow{};
      ScenePrimaryDirectionalLight  primaryLight{};
      SceneStageSlotTable          *slots                  = nullptr;

      template <class T>
      void SetSlot(SceneExtensionTypeId typeId, std::shared_ptr<T> value) const
      {
          if (slots != nullptr) {
              slots->Set(typeId, std::move(value));
          }
      }

      template <class T>
      std::shared_ptr<const T> GetSlot(SceneExtensionTypeId typeId) const noexcept
      {
          return slots != nullptr ? slots->Get<T>(typeId) : std::shared_ptr<const T>{};
      }
  };
  ```
- **`IRenderStageContributor` additions**:
  - Add zero-RTTI capability query moved from `ISceneRenderExtension`:
    ```cpp
    virtual const void *QueryExtensionInterface(SceneExtensionTypeId interfaceId) const noexcept
    {
        (void)interfaceId;
        return nullptr;
    }
    ```
  - Retain `OnMeasureSceneColor(...)` default no-op for read-only HDR metering.
- **Direct lifecycle dispatch in `FrameOrchestrator`**:
  - `FrameOrchestrator::AcknowledgeRetirement` notifies ALL `features.SnapshotExtensions()` on `SceneId` (`OnSceneDestroyed`) and `ViewId` (`OnViewDestroyed`), regardless of whether `SceneRenderPipeline::Prepare` has run.
  - `EncodingWork` stores `sceneExtensions` alongside `features`; `TrySubmitReadyEncodes` calls `OnFrameCommitted(work->sequence)` on every extension in `work->sceneExtensions`, and every discard path (`DiscardEncodingWork`, shutdown/encode failure discard paths) calls `OnFrameDiscarded(sequence)` on every extension in `sceneExtensions`.
  - Remove `SceneRenderPipelineImpl::trackedContributors` and `BuildLegacySceneExtensions`.

### 3. `StagedPersistentBuffer` & `FrameFeaturePrepareContext` Cleanup

- **Header**: `engine/aurora/core/include/aurora/renderer/StagedPersistentBuffer.h` (namespace `sky::aurora`, in `Aurora.Renderer.Interface`; implementation inline or in `Aurora.Core.Static`).
- **Protected test-mock factory on `FrameGraphBuildContext`** (`IRenderFeature.h`):
  - Make `FrameGraphBuildContext` a `friend class` of `FramePersistentBuffer` (or provide a `protected: static FramePersistentBuffer MakePersistentBuffer(BufferHandle, Buffer::Descriptor, std::shared_ptr<const void> owner = {}, std::shared_ptr<const void> borrowerPin = {})` method) so mock `FrameGraphBuildContext` subclasses in unit tests can construct valid `FramePersistentBuffer` instances without opening a public forge constructor to features.
- **Removed from `FrameFeaturePrepareContext`**:
  - `WritePersistentBuffer(...)`
  - `GetBufferDesc(...)`
- **`StagedPersistentBuffer` exact API**:
  ```cpp
  class StagedPersistentBuffer {
  public:
      struct UploadDesc {
          BufferUsageFlags usage{};
          CopyBufferState  finalState    = CopyBufferState::SHADER_READ;
          uint64_t         minCapacity   = 0u;
          uint64_t         alignCapacity = 256u; // 0 or power-of-2 alignment
          bool             allowShrink   = false;
          const char      *debugName     = nullptr;
          const char      *copyLabel     = nullptr;
      };

      void MarkDirty() noexcept;
      bool IsValid() const noexcept;
      bool IsDirty() const noexcept;
      bool IsCommitted() const noexcept;
      uint64_t Capacity() const noexcept;
      uint64_t ValidBytes() const noexcept;
      uint64_t ContentHash() const noexcept;
      const FramePersistentBuffer &Buffer() const noexcept;

      // Validates non-empty data and usage, allocates/grows GPU_ONLY FramePersistentBuffer lazily
      // (preserving previous state on failure), imports via ImportPersistentBuffer, and records
      // Upload+Copy at most once per frame when uninitialized, dirty, resized, or contentHash differs.
      // Never marks committed until OnFrameCommitted(sequence) matches pendingUploadSeq.
      std::variant<FrameError, GraphBufferHandle> EnsureUploaded(FrameGraphBuildContext    &context,
                                                                 std::span<const std::byte> data,
                                                                 const UploadDesc          &desc,
                                                                 uint64_t                   contentHash = 0u);

      // Imports an already-allocated persistent buffer without uploading (returns INVALID_STATE if !IsValid()).
      std::variant<FrameError, GraphBufferHandle> ImportExisting(FrameGraphBuildContext &context,
                                                                 CopyBufferState         finalState = CopyBufferState::SHADER_READ) const;

      void OnFrameCommitted(uint64_t sequence) noexcept;
      void OnFrameDiscarded(uint64_t sequence) noexcept;
      void Reset() noexcept;
  };
  ```
  - **Key state invariants**:
    - `EnsureUploaded` rejects `data.empty()` or `!desc.usage` with `FrameError{FrameErrorCode::INVALID_ARGUMENT, ...}`.
    - Always adds `BufferUsageFlagBit::TRANSFER_DST` to allocated `Buffer::Descriptor::usage` and sets `memory = MemoryType::GPU_ONLY`.
    - `OnFrameCommitted(seq)`: if `pendingUploadSeq.has_value() && (*pendingUploadSeq == 0u || seq >= *pendingUploadSeq)`: promotes `committed = true`, `dirty = false`, `committedValidBytes = pendingValidBytes`, `committedHash = pendingContentHash`, clears `pendingUploadSeq` and `uploadedGraphId`.
    - `OnFrameDiscarded(seq)`: if `pendingUploadSeq.has_value() && (*pendingUploadSeq == 0u || seq == *pendingUploadSeq)`: clears `pendingUploadSeq` and `uploadedGraphId`, sets `dirty = true` (leaves `committed`, `committedValidBytes`, `committedHash` untouched at their last accepted state).
    - `ValidBytes()`: returns `pendingUploadSeq.has_value() ? pendingValidBytes : committedValidBytes`.
    - Multi-view dedup within one frame: when `((frameSeq != 0u && pendingUploadSeq == frameSeq) || (graphId != 0u && uploadedGraphId == graphId))` AND `data.size() == pendingValidBytes` AND `(contentHash == 0u || contentHash == pendingContentHash)` AND buffer was not reallocated, `EnsureUploaded` returns `imp.buffer` without emitting a second `Upload`/`Copy`.

### 4. `PrepareShaderBatch` (`<aurora/shader/ShaderTechnique.h>`)

- **Exact API** (namespace `sky::aurora`, implemented in `engine/aurora/core/src/aurora/shader/ShaderTechnique.cpp`):
  ```cpp
  class FrameFeaturePrepareContext;

  struct ShaderBatchEntry {
      ShaderTechnique technique;
      ShaderHandle   *target   = nullptr;
      bool            required = true;
  };

  FrameOperationResult PrepareShaderBatch(FrameFeaturePrepareContext       &context,
                                          const ShaderResources            &resources,
                                          std::span<const ShaderBatchEntry> entries);
  ```
- **Invariants**:
  - Any `entry.target == nullptr` returns `FrameError{FrameErrorCode::INVALID_ARGUMENT, ...}` before mutating anything.
  - Entries whose `*entry.target` is already valid are skipped (fast no-op when all entries are valid).
  - Validates shader resource readiness (`mode >= ShaderResourceMode::END` -> `INVALID_ARGUMENT`; missing `sources` in `DEVELOPMENT` or missing `products` in `PRODUCTS` -> `INVALID_STATE` if any required entry is uncompiled; if only optional entries are uncompiled, leaves them invalid and returns `FrameOperationComplete{}`).
  - Compiles each uncompiled entry via `CompileShaderTechnique(resources, context.GetRendererInfo().backend, entry.technique)` (mapping `RendererError` to `FrameError{FrameErrorCode::COMPILE_FAILED, err->message}`) and creates via `context.CreateShader(...)`.
  - On failure of a `required` entry: destroys ONLY the shaders newly created in this `PrepareShaderBatch` call (leaving pre-existing valid handles intact), resets those targets to `ShaderHandle{}`, and returns the `FrameError`.
  - On failure of an optional (`required == false`) entry: leaves `*entry.target = ShaderHandle{}` and continues without rolling back other entries.

### 5. `ViewportWorldBindingTracker` (`<aurora/renderer/ViewportWorldBindingTracker.h>`)

- **Exact API** (namespace `sky::aurora`, header-only in `Aurora.Renderer.Interface`):
  ```cpp
  class ViewportWorldBindingTracker {
  public:
      using ViewportKey = std::pair<uint32_t, uint32_t>;
      using ViewKey     = std::pair<uint32_t, uint32_t>;
      using SceneKey    = std::pair<uint32_t, uint32_t>;

      static constexpr ViewportKey MakeKey(ViewportId id) noexcept { return {id.index, id.generation}; }
      static constexpr ViewKey     MakeKey(ViewId id) noexcept { return {id.index, id.generation}; }
      static constexpr SceneKey    MakeKey(SceneId id) noexcept { return {id.index, id.generation}; }

      template <class HasResidentWorldFn>
      void SyncPreparedViews(std::span<const PreparedViewData> views,
                             std::span<const ViewportId>       explicitUnbinds,
                             HasResidentWorldFn              &&hasResidentWorld);

      void                BindViewport(ViewportId output, const Uuid &worldId);
      void                UnbindViewport(ViewportId output);
      void                UnbindWorld(const Uuid &worldId);
      std::optional<Uuid> FindWorld(ViewportId output) const noexcept;
      bool                IsRetired(ViewportId output) const noexcept;
      void                OnViewDestroyed(ViewId view);
      void                OnSceneDestroyed(SceneId scene);
      void                Reset() noexcept;
  };
  ```
- **Invariants**: Preserves exact Terrain/Vegetation semantics: tracks `hasObservedPreparedViews`, prunes stale `viewBindings` & `viewportWorlds` once views have been observed, applies explicit unbinds to both active & retired maps, recovers `retiredViewportWorlds` when `activeOutputs` is non-empty and `hasResidentWorld(worldId)` is true (retaining them across 0-view transitional frames), moves last-unreferenced viewports to `retiredViewportWorlds` on `OnViewDestroyed`/`OnSceneDestroyed`.

### 6. `SceneExtensionSessionHelper<FeatureType>` (`<aurora/adaptor/renderer/SceneExtensionSessionHelper.h>`)

- **Header location**: `engine/aurora/world_bridge/include/aurora/adaptor/renderer/SceneExtensionSessionHelper.h` (4th public header of `Aurora.WorldBridge.Interface`, alongside `ISceneLightInputProvider.h`, `ISceneRenderExtensionSource.h`, `SceneRenderExtensionSourceRegistry.h`).
- **Exact API** (namespace `sky::aurora`):
  ```cpp
  template <class FeatureType>
  class SceneExtensionSessionHelper {
  public:
      static_assert(std::is_base_of_v<IRenderStageContributor, FeatureType>,
                    "FeatureType must derive from IRenderStageContributor");

      struct Session {
          std::shared_ptr<FeatureType> feature;
          bool                         isNewSession = false;
      };

      explicit SceneExtensionSessionHelper(RenderFeatureId featureId) noexcept;

      template <class FactoryFn>
      std::variant<RendererError, Session> BeginAppend(const SceneExtensionSourceContext &context, FactoryFn &&factory) const;

      void Commit(FramePacket &packet, const SceneExtensionSourceContext &context, const Session &session);
      void RequestRetire();

      RenderFeatureId              GetFeatureId() const noexcept;
      RenderFeatureId              GetRegisteredScene() const noexcept;
      uint64_t                     GetHostEpoch() const noexcept;
      std::shared_ptr<FeatureType> GetFeature() const noexcept;
      const ShaderResources       &GetShaders() const noexcept;
  };
  ```
- **Invariants**:
  - `BeginAppend` rejects `!id.IsValid() || !context.scene.IsValid() || context.hostEpoch == 0u` with `RendererErrorCode::NOT_READY`; rejects `context.shaders.mode >= ShaderResourceMode::END` with `INVALID_ARGUMENT`; rejects missing shader sources/products with `NOT_READY`; on an active session (`registeredScene == context.scene && hostEpoch == context.hostEpoch`), rejects ANY change to `shaders.mode`, `shaders.sources`, or `shaders.products.Get()` with `INVALID_ARGUMENT`.
  - `BeginAppend` is `const` and never mutates session state; `Commit` emits `RegisterSceneExtension{id, context.scene, session.feature}` iff `session.isNewSession` and updates `registeredScene`, `hostEpoch`, `feature`, and `shaders`.
  - `RequestRetire` pushes `SceneExtensionRetirementQueue::Get()->Request(id, registeredScene)` if `registeredScene.IsValid()`, then clears `registeredScene`, `hostEpoch`, `feature`, `shaders`.

### 7. `CpuPickableGeometry` Extension & `Water.RenderAdaptor.Static` / `RecastNavigation.Render.Static` Decoupling

- **`CpuPickableGeometry`** (`engine/aurora/core/include/aurora/renderer/RenderResourceProxies.h`):
  - Add optional per-vertex channels populated alongside `positions` when present in `MeshGeometryData` (`NORMAL` `F_RGB32`, `UV1` `F_RG32` — empty when absent):
    ```cpp
    struct CpuPickableGeometry {
        std::vector<Vector3>         positions;
        std::vector<Vector3>         normals;
        std::vector<Vector2>         uvs;
        std::vector<uint32_t>        indices;
        std::vector<CpuSubMeshRange> subMeshes;
        AABB                         bounds;
    };
    ```
  - `AssetResourceFeeder::ExtractPickableGeometry` extracts `NORMAL` (`F_RGB32`, semanticIndex 0) and `UV1` (`F_RG32`, semanticIndex 0) when present within `vertexStride`, validating finite values.
- **`Water.RenderAdaptor.Static`** (`engine/water/adaptor/render/CMakeLists.txt`):
  - Link `Water.Render.Static`, `Framework`, `Aurora.WorldBridge.Interface`, `Weather.Interface` — **NO `Aurora.Adaptor.Static`**.
  - `WaterRenderSource`:
    - Resolves `flowMapAsset` via `context.resources->ResolveImage(flowId, context.renderer, SceneImageUsage::MATERIAL)` (returns `NOT_READY` if `context.resources == nullptr` when a flow map is referenced).
    - Resolves `customMeshAsset` via `context.resources->ResolveMeshGeometry(meshId, context.renderer)` + `SubscribeCpuGeometry()` + `GetCpuGeometry()`, building a `WaterMeshPatch` (default normal `{0, 1, 0}` when `cpu->normals.size() != cpu->positions.size()`, default UV `{0, 0}` when `cpu->uvs.size() != cpu->positions.size()`, rejecting non-finite or out-of-range indices), caching by `(meshId, revision)` with LRU/unused eviction before active same-frame eviction (`MAX_WATER_MESH_CACHE_ENTRIES = 128`), and unsubscribing cleanly on eviction / `RequestRetire()` / destruction.
    - Passes `std::shared_ptr<const WaterMeshPatch>` + `customMeshKey` directly inside `WaterEncodedDrawExtras` into `EncodeWaterFrame(...)` -> zero-copy `WaterFrameSnapshot` (zero calls to `RegisterCustomMesh`/`PruneCustomMeshes`).
- **`RecastNavigation.Render.Static`** (`plugins/recast/render/CMakeLists.txt`):
  - `NavigationRenderBridge.h` includes `<aurora/adaptor/renderer/ISceneRenderExtensionSource.h>` instead of `<aurora/adaptor/renderer/RenderSceneBridge.h>`.
  - Links `Navigation`, `Aurora.WorldBridge.Interface`, `Aurora.Core.Static` — **NO `Aurora.Adaptor.Static`**.

### 8. `WaterRenderFeature` Zero-Copy Snapshot, Contributor Migration & 4-File Split

- **Header (`engine/water/render/include/water/render/WaterRenderFeature.h`)**:
  ```cpp
  constexpr aurora::SceneExtensionTypeId WATER_FRAME_SNAPSHOT_TYPE =
      aurora::MakeSceneExtensionTypeId("sky::water::WaterFrameSnapshot");

  struct WaterEncodedDrawExtras {
      uint32_t                              flowResourceIndex = std::numeric_limits<uint32_t>::max();
      std::shared_ptr<const WaterMeshPatch> customMesh;
      uint64_t                              customMeshKey     = 0u;
  };

  struct WaterFrameSnapshot final : aurora::SceneExtensionSnapshot<WaterFrameSnapshot, WATER_FRAME_SNAPSHOT_TYPE> {
      WaterRenderFrame                    frame;
      std::vector<WaterEncodedDrawExtras> drawExtras;
  };
  ```
  - `EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId)` and `EncodeWaterFrame(const WaterRenderFrame &, aurora::ViewportId, std::span<const WaterEncodedDrawExtras>)` emit a zero-copy `WaterFrameSnapshot` (`payload.bytes` empty, `payload.snapshot` populated), validating all water/FFT/anomaly/overlap/custom-mesh constraints before returning.
  - `DecodeWaterRenderFrame(const aurora::FrameExtensionPayload &)` validates `payload.feature == Name("water.surface")`, non-empty valid `outputs`, non-null `WaterFrameSnapshot`, empty `payload.bytes`, valid `drawExtras` & `flowResourceIndex` bounds (`< payload.resources.size()` when != `UINT32_MAX`), and all water/anomaly/custom-mesh invariants, returning `WaterRenderFrame` without mutating caller state on error.
  - `WaterRenderFeature final : public aurora::IRenderStageContributor`:
    - `GetStageMask()` -> `aurora::StageBit(aurora::RenderStage::SKY_AND_MEDIUM)`
    - `GetOrder()` -> `75u`
    - Removes `RegisterCustomMesh`, `HasCustomMesh`, `PruneCustomMeshes`, `customMeshMutex`, `registeredCustomMeshes`, and `retiredBuffers`.
    - Implements `OnPrepare`, `OnBuildStage`, `OnFrameCommitted`, `OnFrameDiscarded`, `OnRetired`.
    - Uses `StagedPersistentBuffer` for `PersistentMeshGpu` (vb/ib), `identityInstanceGpu`, `oceanSeedGpuCache`, `staticInstanceCache` (preserving transparent transient `context.Upload` fallback when `CreatePersistentBuffer` returns `UNSUPPORTED`), and propagates `OnFrameCommitted`/`OnFrameDiscarded` to every `StagedPersistentBuffer`.
    - Replaces all 4 `PassResourceBindings::Fetch(Name)` calls with `Fetch(slot)`.
- **Internal 4-file decomposition under `engine/water/render/src/`**:
  - `WaterRenderFeature.cpp`: Snapshot validation/encoding/decoding, `WaterRenderFeature` orchestration (`OnPrepare`, `OnBuildStage`, `OnFrameCommitted`, `OnFrameDiscarded`, `OnRetired`), `WaterRenderInternal.h` private shared structs.
  - `WaterProceduralAssets.cpp`: Procedural detail texture (Voronoi/FBM mip chain), 1x1 fallback images, unit grids, polar funnel / plunging ribbon mesh generators, and `StagedPersistentBuffer` mesh upload helper.
  - `WaterFftPass.cpp`: 3-cascade 256x256 JONSWAP Compute FFT pass builder (`H0` init, horizontal, vertical, mip chain).
  - `WaterMeshletCuller.cpp`: 5-mip Hi-Z pyramid (`WaterHiZ.slang`), ocean octree seed caching, and GPU/CPU meshlet culling (`WaterMeshletCull.slang`).
  - `WaterSurfacePass.cpp`: Capped half-res `"water.scene.copy"`, unified `BindWaterDepthPass()` (replacing 4x duplicated depth pass bindings), TBDR `FrameSubpassChain` (`"water.depth"` -> `"water.surface"` -> `"water.tsaa.reactive"`), and scene lighting/medium extraction via `SceneStageViewContext`.

### 9. Target Link-Closure & Configuration Enforcement (`python/tests/test_aurora_configuration.py`)

- Update `test_world_bridge_interface_exports_only_three_headers` -> `test_world_bridge_interface_exports_only_four_headers` expecting `{ISceneLightInputProvider.h, ISceneRenderExtensionSource.h, SceneExtensionSessionHelper.h, SceneRenderExtensionSourceRegistry.h}`.
- Update `test_global_cmake_transitive_link_closure_enforces_layering_boundaries`:
  - Forbid `Aurora.Pipeline.Static` in transitive closure of `Water.Render.Static`, `Weather.Render.Static`, `Particle.RenderFeature.Static`, `Terrain.RenderFeature.Static`, `Vegetation.RenderFeature.Static`.
  - Forbid `Aurora.Adaptor.Static` in transitive closure of `Water.RenderAdaptor.Static` and `RecastNavigation.Render.Static`.
- Update `check_source_owners` to include `core/src/renderer/SceneMedium.cpp` in `Aurora.ResourceData.Static`.
- Update `test_external_render_features_and_plugin_boundaries` to remove `Aurora.Pipeline.Static` from all external render features and add `engine/water/render`, `engine/water/adaptor/render`, and `plugins/recast/render`.
- Remove `#if defined(SKY_AURORA_WORLD_BRIDGE)` conditional include blocks from `ParticleRenderFeature.h`, `TerrainRenderFeature.h`, and `VegetationRenderFeature.h`; update any source/test file that relied on transitive inclusion to include `*RenderSource.h` explicitly.

## Risks / Trade-offs

- **Mock `FrameGraphBuildContext` in unit tests**: Switching persistent buffers in Water/Terrain/Vegetation/Particle to `StagedPersistentBuffer` (using `FrameGraphBuildContext::CreatePersistentBuffer` / `ImportPersistentBuffer`) requires unit test mocks to override `CreatePersistentBuffer` / `ImportPersistentBuffer` via protected `FrameGraphBuildContext::MakePersistentBuffer`. All affected unit test fixtures will be migrated cleanly in Wave 3.
- **Direct `OnFrameCommitted`/`OnFrameDiscarded` dispatch from `FrameOrchestrator`**: Any test invoking `SceneRenderPipeline::OnFrameSubmitted` directly without `FrameOrchestrator` will no longer trigger `trackedContributors` on extensions; tests that exercise full contributor lifecycle go through `FrameOrchestrator` (or call contributor hooks directly).
- **`WaterRenderSource` without `context.resources`**: Removing the duplicate `AssetManager`/`ConvertSceneTextureData` fallback from `WaterRenderSource` means referencing a flow map or custom mesh with `context.resources == nullptr` returns explicit `RendererErrorCode::NOT_READY`; `Water.RenderAdaptorTest` will wire `AssetResourceFeeder` (or a mock `ISceneResourceSource`) just like `ParticleRenderTest` and `Stage4BridgeUnifiedLodTest`.
