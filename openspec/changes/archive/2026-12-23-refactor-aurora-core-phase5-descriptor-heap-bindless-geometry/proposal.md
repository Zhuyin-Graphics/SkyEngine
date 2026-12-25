# Change: Phase 5 — VK_EXT_descriptor_heap, Four-Backend BindlessHandle & UnifiedGeometryPool

## Why

Phases 0–4 stabilized Aurora's FrameGraph backend, 3-domain concurrency, 6-SlotMap `RenderResourceManager`, multi-stage `SceneRenderPipeline`, and thin `Aurora.Adaptor`. Three high-performance backend/resource upgrades remain from the approved architecture design:

1. **Vulkan `VK_EXT_descriptor_heap`**: `IVulkanBindingBackend` currently has only `VulkanDescriptorSetBackend`. Modern Vulkan drivers supporting `VK_EXT_descriptor_heap` can eliminate `VkDescriptorSet`/`VkDescriptorPool`/`VkPipelineLayout` overhead while reusing identical standard SPIR-V shaders.
2. **Four-Backend Unified `BindlessHandle`**: `BindlessHandle` exists on `IRenderBackend`/`MockRenderBackend`, but concrete `Device` backends (Vulkan Heap, Vulkan 1.2 Indexing fallback, DX12 SM6.6, and Metal HandleTable + `useHeap:`/`useResource:` residency) lack a unified generational registration table.
3. **Static Mesh `UnifiedGeometryPool`**: `RenderResourceManager` currently creates two standalone GPU buffers per mesh, causing allocation bloat and bind churn at scale.

## What Changes

- **Vulkan `VK_EXT_descriptor_heap` (`VulkanDescriptorHeapBackend`)**:
  - Extend `VulkanConfig` with `VulkanBindingMode { AUTO, DESCRIPTOR_HEAP, DESCRIPTOR_SET, END }` (plus optional `--aurora-vulkan-binding-mode` CLI flag in `AuroraModule`).
  - Negotiate `VK_EXT_descriptor_heap`, `bufferDeviceAddress`, `maintenance5`, `maxPushDataSize >= 256`, and descriptor heap properties under `#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME`, with strict fail-closed on explicit `DESCRIPTOR_HEAP` and automatic fallback to `DESCRIPTOR_SET` under `AUTO`.
  - Implement pure-CPU testable `VulkanDescriptorHeapLayout` (256B push data partition: `[0..127]` user push constants, `[128..159]` per-set resource/sampler heap base indices; aligned heterogeneous resource stride; driver reserved tail range; `VkShaderDescriptorSetAndBindingMappingInfoEXT` reusing standard SPIR-V).
  - Mount `VulkanDescriptorHeapBackend` behind `IVulkanBindingBackend`, wiring `VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT` (`layout = VK_NULL_HANDLE`), `vkWriteResourceDescriptorsEXT`/`vkWriteSamplerDescriptorsEXT` (no `VkImageView` creation for sampled/storage descriptors), per-slot heap ring allocation with compile-transaction rollback, `vkCmdBindResourceHeapEXT`/`vkCmdBindSamplerHeapEXT` on primary and parallel secondary CBs, and `vkCmdPushDataEXT`.
- **Four-Backend Unified `BindlessHandle` & `MetalBindlessTable`**:
  - Add reusable generational `BindlessSlotTable` in `Aurora.FrameBackend.Static` and unified `RegisterBindlessImage`/`RegisterBindlessBuffer`/`RegisterBindlessSampler`/`UnregisterBindless` + `DeviceCapability::{bindlessCapability, maxBindlessResources, maxBindlessSamplers}` on `Device`.
  - Implement all 4 native paths: Vulkan `INDEX_HEAP` (`VK_EXT_descriptor_heap`), Vulkan 1.2 `DESCRIPTOR_INDEXING` (`UPDATE_AFTER_BIND` + `PARTIALLY_BOUND` fallback), DX12 SM6.6 `INDEX_HEAP`, and Metal `HANDLE_TABLE` (`MetalBindlessTable` with 64-bit GPU resource IDs and automatic `useHeap:`/`useResource:` residency in `MetalFrameCompiler`).
- **`UnifiedGeometryPool` Static Mesh Sub-Allocation**:
  - Implement coalescing free-list large-page sub-allocator `UnifiedGeometryPool` in `Aurora.Core.Static` (dedicated overflow fallback for meshes larger than page size, deferred serial-based range release via `SerialRetirementQueue`, empty-page reclamation, and zero-leak shutdown).
  - Integrate `UnifiedGeometryPool` into `RenderResourceManager` so resident meshes sub-allocate aligned ranges inside shared vertex/index pages with full hot-reload, LRU eviction, and telemetry support.

## Impact

- `engine/aurora/rhi/interface`: `VulkanConfig.h`, `BindlessTypes.h`, `Device.h`
- `engine/aurora/rhi/common`: `BindlessSlotTable.h`, `MockRenderBackend.cpp`
- `engine/aurora/rhi/vulkan`: `VulkanDeviceCapabilities.h`, `VulkanFunctions.{h,cpp}`, `VulkanDevice.{h,cpp}`, `VulkanBuffer.{h,cpp}`, `VulkanImage.{h,cpp}`, `VulkanSampler.{h,cpp}`, `VulkanPipelineState.{h,cpp}`, `rdg/VulkanBindingBackend.h`, `rdg/VulkanDescriptorHeapLayout.h`, `rdg/VulkanDescriptorHeapBackend.cpp`, `rdg/VulkanDeviceFrameContext.{h,cpp}`, `rdg/VulkanGraphCompiler.cpp`, `rdg/VulkanGraphResources.{h,cpp}`, `rdg/VulkanDynamicScopeEmitter.cpp`, `rdg/VulkanRenderPassScopeEmitter.cpp`, `VulkanBindlessTable.{h,cpp}`
- `engine/aurora/rhi/dx12`: `D3D12Device.{h,cpp}`, `D3D12BindlessTable.{h,cpp}`
- `engine/aurora/rhi/metal`: `MetalDevice.{h,mm}`, `MetalBindlessTable.{h,mm}`, `rdg/MetalFrameCompiler.mm`
- `engine/aurora/core`: `RenderResourceHandles.h`, `resource/UnifiedGeometryPool.{h,cpp}`, `resource/RenderResourceManager.{h,cpp}`
- `engine/aurora/adaptor`: `AuroraModule.cpp`
- Tests: `VulkanDeviceCapabilitiesTest.cpp`, `BackendCommonTest.cpp`, `MockRenderBackendTest.cpp`, `ResourceTest.cpp`, `RenderResourceManagerTest.cpp`, `RendererHostTest.cpp`
