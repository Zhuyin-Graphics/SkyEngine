# Design: Phase 5 — VK_EXT_descriptor_heap, Four-Backend BindlessHandle & UnifiedGeometryPool

## 1. Vulkan `VK_EXT_descriptor_heap` behind `IVulkanBindingBackend`

### Capability Negotiation & Compile-Time Gating
- All `VK_EXT_descriptor_heap` structs, constants, and entry points are guarded by `#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME` so hosts with older Vulkan headers continue to compile cleanly on `VulkanDescriptorSetBackend`.
- `VulkanConfig::bindingMode` selects `AUTO` (default), `DESCRIPTOR_HEAP`, or `DESCRIPTOR_SET` (with exclusive `END` sentinel).
- Under `AUTO`, `NegotiateVulkanDevice` queries `VkPhysicalDeviceDescriptorHeapFeaturesEXT`, `VkPhysicalDeviceBufferDeviceAddressFeatures`, and `VkPhysicalDeviceDescriptorHeapPropertiesEXT` only when `VK_EXT_descriptor_heap` and its prerequisites (`bufferDeviceAddress` via core 1.2 or `VK_KHR_buffer_device_address`, plus `maintenance5` via core 1.4 or `VK_KHR_maintenance5` for `VkPipelineCreateFlags2CreateInfo`) are advertised. Enabling requires `descriptorHeap == VK_TRUE`, `bufferDeviceAddress == VK_TRUE`, `maxPushDataSize >= 256`, nonzero resource/sampler descriptor sizes and heap alignments, and all 6 device entry points (`vkGetBufferDeviceAddress`, `vkWriteResourceDescriptorsEXT`, `vkWriteSamplerDescriptorsEXT`, `vkCmdBindResourceHeapEXT`, `vkCmdBindSamplerHeapEXT`, `vkCmdPushDataEXT`).
- Under explicit `DESCRIPTOR_HEAP`, any missing prerequisite returns a deterministic initialization error (fail-closed). Under `DESCRIPTOR_SET`, no descriptor-heap features are queried or enabled.
- Shaders using `ShaderResourceType::INPUT_ATTACHMENT` (TBDR local read) are explicitly flagged by `BuildVulkanDescriptorHeapMappings` so callers know they require `DESCRIPTOR_SET` fallback unless local-read heap mapping is explicitly supported.

### Deterministic 256B Push-Data Partition & SPIR-V Reuse
- `VulkanDescriptorHeapLayout` partitions `vkCmdPushDataEXT` into:
  - `[0 .. 127]`: user `FramePushConstants` (100% identical to `VulkanDescriptorSetBackend`, DX12, and Metal).
  - `[128 .. 159]`: `VulkanHeapPushHeader { uint32_t resourceBase[4]; uint32_t samplerBase[4]; }` (32B for sets `0..3`; `[160..255]` reserved for future use).
- Heterogeneous resource descriptors share one aligned stride:
  `resourceStride = AlignUp(max(imageDescriptorSize, bufferDescriptorSize), max(imageDescriptorAlignment, bufferDescriptorAlignment))`.
- Sampler descriptors use `samplerStride = AlignUp(samplerDescriptorSize, samplerDescriptorAlignment)`.
- Heap backing buffers include the mandatory driver-reserved tail range (`reservedRangeOffset = AlignUp(usableBytes, heapAlignment)`, `totalBytes = reservedRangeOffset + min*HeapReservedRange <= max*HeapSize`), which host descriptor writes never touch.
- Standard SPIR-V binaries (`set`/`binding`) are reused verbatim by chaining `VkShaderDescriptorSetAndBindingMappingInfoEXT` (`VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT`) onto each `VkPipelineShaderStageCreateInfo::pNext`, with `VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT` and `layout = VK_NULL_HANDLE`.
- Dynamic buffer bindings (`*_DYNAMIC`) resolve to final `deviceAddress + baseOffset + dynamicOffset` entries written into the per-frame transient heap slice.
- `IVulkanBindingBackend::BeginCommandBuffer(...)` binds both heaps on primary command buffers AND explicitly rebinds the exact same heap addresses at the head of every parallel secondary command buffer (with `VkCommandBufferInheritanceDescriptorHeapInfoEXT` chained in `VkCommandBufferInheritanceInfo::pNext`), guaranteeing compliance with Vulkan secondary-CB state rules.

## 2. Four-Backend Unified `BindlessHandle` & `MetalBindlessTable`

- `BindlessHandle` carries `{index, generation, kind}` (defaulting `kind = BindlessResourceKind::END` so existing 2-field initializers remain valid) so `UnregisterBindless` unambiguously routes sampler handles vs resource handles without cross-space index collisions.
- `BindlessSlotTable` (`engine/aurora/rhi/common/BindlessSlotTable.h`) provides a thread-safe, generational free-list allocator split into resource `[0..maxResources)` and sampler `[0..maxSamplers)` index spaces, rejecting foreign/stale/double-unregistered handles and bumping generations on free.
- `Device` exposes `RegisterBindlessImage`, `RegisterBindlessBuffer`, `RegisterBindlessSampler`, and `UnregisterBindless` alongside `DeviceCapability::{bindlessCapability, maxBindlessResources, maxBindlessSamplers}`:
  1. **Vulkan `INDEX_HEAP`**: writes descriptors into persistent `[0..N_bindless)` heap prefix via `vkWriteResourceDescriptorsEXT` / `vkWriteSamplerDescriptorsEXT` (and backs `VulkanDevice::CreateDescriptorHeap`).
  2. **Vulkan `DESCRIPTOR_INDEXING` fallback**: negotiates Vulkan 1.2 `descriptorIndexing` (`UPDATE_AFTER_BIND` + `PARTIALLY_BOUND` + `RUNTIME_DESCRIPTOR_ARRAY`) and manages a persistent 4-binding `UPDATE_AFTER_BIND` `VkDescriptorSet` (`SAMPLED_IMAGE`, `STORAGE_IMAGE`, `STORAGE_BUFFER`, `SAMPLER`), updating slots live via `vkUpdateDescriptorSets`.
  3. **DX12 SM6.6 `INDEX_HEAP`**: `D3D12BindlessTable` owns persistent shader-visible `CBV_SRV_UAV` and `SAMPLER` heaps, writing SRV/UAV/CBV/Sampler views directly into allocated slot indices.
  4. **Metal `HANDLE_TABLE`**: `MetalBindlessTable` owns GPU-visible `MTLBuffer` handle tables storing 64-bit GPU resource IDs (`MTLResourceID` / `gpuAddress`) and a live residency set (`id<MTLResource>` + `MTLResourceUsage`), automatically invoking `[encoder useHeap:]` / `[encoder useResource:usage:stages:]` at render and compute encoder setup inside `MetalFrameCompiler.mm`.

## 3. `UnifiedGeometryPool` Large-Page Static Mesh Sub-Allocation

- `UnifiedGeometryPool` (`engine/aurora/core/src/renderer/resource/UnifiedGeometryPool.{h,cpp}`) manages separate vertex and index large GPU buffer pages (`BufferUsageFlagBit::VERTEX | STORAGE | TRANSFER_DST` and `INDEX | STORAGE | TRANSFER_DST`) with sorted coalescing free-lists per page.
- Requests `<= pageSize` sub-allocate aligned byte ranges (`vertexAlignment = 16`, `indexAlignment = 4`) from an existing page via best-fit search or lazily allocate a new page via `IRenderBackend::CreateBuffer`.
- Requests `> pageSize` transparently allocate a dedicated overflow `BufferHandle` (`pageIndex = UINT32_MAX`), preserving correctness for unusually large meshes without hard caps.
- Releases run strictly through `SerialRetirementQueue` (`completedSerial >= retireAfterSerial`), preventing live in-flight draws from ever racing with sub-range reuse. Completely empty secondary pages are reclaimed on demand and all pages/overflow buffers are destroyed on `Shutdown()`.
- `RenderResourceManager` wires mesh uploads, hot-reloads, LRU eviction, destruction, and telemetry (`geometryVertexPages`, `geometryIndexPages`, `geometryPoolCapacityBytes`, `geometryPoolUsedBytes`) through `UnifiedGeometryPool`, exposing each mesh's `(vertexBuffer, vertexBufferOffset, vertexBufferSize)` and `(indexBuffer, indexBufferOffset, indexBufferSize)` on `MeshResourceSlot`.
