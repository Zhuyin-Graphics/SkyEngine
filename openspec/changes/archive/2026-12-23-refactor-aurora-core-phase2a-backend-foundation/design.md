## Context

Phase 2 of the Aurora Render Core reorganization replaces the legacy imperative RHI with a clean `FrameGraph Execution Backend`. To keep diffs reviewable and preserve green GPU verification at every commit, Phase 2 is split into:
- **Phase 2A (this change)**: Decompose `FrameGraphAnalysis.cpp`, establish the `aurora/backend/` contracts (`BackendTypes`, `BindlessTypes`, `IRenderBackend`), deliver zero-allocation common primitives (`GraphicsPipelineKey`, `FrameGraphArena`, `FrameUploadArena`, `SerialRetirementQueue`, `MockRenderBackend`), add `TransientMemoryRequirements` caching and lock-free GPU creation to `FrameTransientPool`, add inline `FramePushConstants` to the Graph IR, and retire legacy OOP `aurora/resource/*` wrappers.
- **Phase 2B (next change)**: Unified `+Y up` coordinate system (Vulkan 1.1 negative viewport + fullscreen shader audit), unified `VulkanGraphCompiler` (`IVulkanScopeEmitter` + `IVulkanBindingBackend`), 4-file `D3D12FrameCompiler` decomposition, direct-encoder `MetalFrameCompiler`, async Present, and retiring external imperative RHI protocols.

## Goals / Non-Goals

**Goals:**
- Split the 2,060-line `FrameGraphAnalysis.cpp` into 4 focused units sharing `GraphIntervalSet` with `RenderPassPlanner.cpp`.
- Eliminate heap allocations in `FramePipelineKey` (`GraphicsPipelineKey` fixed-capacity POD + 64-bit hash).
- Provide reusable, well-tested common primitives (`FrameGraphArena`, `FrameUploadArena`, `SerialRetirementQueue`, `MockRenderBackend`) ready for Phase 2B backends and Phase 3 `RenderScene` runtime.
- Cache `TransientMemoryRequirements` inside `FrameTransientPool` and avoid holding `mutex` during slow GPU heap/resource creation.
- Retire all unused `Device*`-holding OOP `aurora/resource/*` headers and dead `Create*FromAsset` factories while preserving `AssetTraits<Mesh/Texture/Material/MaterialInstance/LodGroup>` compatibility via pure-CPU `AssetTags.h`.

**Non-Goals:**
- Modifying Vulkan viewport Y orientation or backend compiler implementations (Phase 2B).
- Removing `DeviceFrameContext` or legacy imperative RHI headers while existing RHI tests still execute them (Phase 2B).

## Decisions

### 1. 4-File `FrameGraphAnalysis` Split Sharing `GraphIntervalSet`
- **Decision**: Decompose `engine/aurora/rhi/interface/src/rdg/FrameGraphAnalysis.cpp` into `GraphIntervalSet.{h,cpp}` (publicly exported from `aurora/rdg/GraphIntervalSet.h` so `Aurora.FrameBackend.Static` / `RenderPassPlanner.cpp` reuse the exact same interval coalescing and overlap routines), `GraphValidator.cpp`, `GraphBindingChecker.cpp`, and `GraphCullingAndLifetimes.cpp` (sharing internal helpers via private `GraphAnalysisInternal.h`).
- **Rationale**: Eliminates duplicated interval math between `FrameGraphAnalysis` and `RenderPassPlanner`, keeps each translation unit ~300–600 lines, and prepares `GraphBindingChecker` to validate `FramePushConstants` and future compact binding tables cleanly.

### 2. Compact Zero-Heap `GraphicsPipelineKey` Backing `FramePipelineKey`
- **Decision**: Define `GraphicsPipelineKey` in `engine/aurora/rhi/common/GraphicsPipelineKey.h` storing fixed-capacity inline arrays (`MAX_COLOR_ATTACHMENTS = 8` formats & packed blend states, `MAX_VERTEX_BINDINGS = 16` streams, `MAX_VERTEX_ATTRIBUTES = 16` packed attributes with FNV-1a semantic hash, shader pointer/handle, depth/cull state, attachment signature, epoch/scope/subpass) with zero `std::vector` or `std::string` allocations, and implement `FramePipelineKey` directly on top of it (keeping a lightweight constructor from `RasterDraw` so Vulkan/DX12/Metal callers require minimal churn until Phase 2B).
- **Rationale**: Hot-path PSO cache lookups previously constructed `RasterDraw` copies with 3 heap vectors and `std::string` semantic names on every single draw call. Inline fixed-capacity POD hashing makes cache lookup strictly O(1) with zero heap allocations.

### 3. `FrameTransientPool` Requirements Cache & Lock-Free GPU Allocation
- **Decision**: Add an epoch-keyed `TransientMemoryRequirements` cache (`std::unordered_map` keyed by canonical buffer/image storage descriptor) in `FrameTransientPool` so steady-state frames never re-invoke `device.GetTransient*MemoryRequirements()`, and unlock `mutex` around `device.CreateTransientHeap`, `device.CreateAliasingBuffer/Image`, and `device.CreateBuffer/Image` (re-checking/inserting under lock with clean discard on race or failure).
- **Rationale**: Eliminates redundant driver allocation-info queries (which create/destroy temporary `VkImage`s on Vulkan) and ensures `GetStats()` / concurrent readers are never blocked behind driver memory allocation calls.

### 4. `aurora/backend/` Contracts & `MockRenderBackend`
- **Decision**: Place the new `BackendTypes.h`, `BindlessTypes.h`, and `IRenderBackend.h` headers under `engine/aurora/rhi/interface/include/aurora/backend/` (exposed by `Aurora.RHI.Interface`, zero legacy imperative RHI includes) and implement `MockRenderBackend.{h,cpp}` in `Aurora.FrameBackend.Static`.
- **Rationale**: Allows Phase 2B backends and Phase 3 `RenderDeviceSession`/`FrameOrchestrator` to target `IRenderBackend` cleanly and run full deterministic CPU concurrency, upload, readback, serial retirement, and `DEVICE_LOST` tests without requiring a GPU.

### 5. Lightweight Pure-CPU `AssetTags.h` Replacing Legacy OOP `aurora/resource/*`
- **Decision**: Move pure-CPU asset tag shells (`Mesh`, `Texture`, `Material`, `MaterialInstance`), `MaterialPropertyType` (`using MaterialPropertyType = ShaderValueType;`), `MaterialRenderState`, `MaterialTechnique`, `IsTextureProperty`, `SizeOfPropertyType`, `MaterialPropertyTypeOf`, and `IsValidMaterialSampler` into `engine/aurora/core/include/aurora/resource/AssetTags.h`, keep pure-CPU `LodGroup.h`, `Skin.h`, and `MaterialSchema.h`, and delete the 10 unused `Device*`-holding OOP resource headers plus dead `ImageResource.h`/`ImageAsset.cpp`/`MaterialResource.h`/`MaterialAsset.cpp`.
- **Rationale**: Preserves 100% compatibility with `AssetTraits<sky::aurora::*>` across `adaptor`, `cook`, `editor`, and `plugins/jolt` while removing ~2,000 lines of obsolete GPU wrapper code and blocking `~Texture()` upload paths.

## Risks / Trade-offs

- **[Risk] `GraphicsPipelineKey` fixed attribute cap (`16`) vs arbitrary draw attribute count** -> **Mitigation**: `MAX_VERTEX_BINDINGS = 16` and `MAX_VERTEX_ATTRIBUTES = 16` already match `ShaderReflection` (`SlangReflectionExtractor` enforces `reflection.vertexInputs.size() <= 16`) and `GraphValidator` caps; `GraphicsPipelineKey::TryBuild` explicitly validates counts instead of silently truncating.
- **[Risk] Unlocking `FrameTransientPool::mutex` during GPU allocation could allow two concurrent threads to evict/allocate over budget** -> **Mitigation**: Reserve budget bytes under the lock before unlocking (rolling back reservation on allocation failure) and re-verify capacity on commit, maintaining strict budget invariants.
