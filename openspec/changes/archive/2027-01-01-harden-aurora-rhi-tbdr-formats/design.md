## Context

Aurora's RHI and renderer on `origin/main` already unify `+Y up` clip space across Vulkan/DX12/Metal, execute single-pass `AnalyzeFrameGraph`, plan TBDR subpasses via `RenderPassPlanner`, and support `FrameSubpassChain` across Vulkan RenderPass2, Vulkan `VK_KHR_dynamic_rendering_local_read`, and Metal programmable blending. However, four foundational RHI/TBDR/format gaps remain before HDR pre-exposure and a dedicated Mobile forward pipeline can be built cleanly:

1. **No 32-bit packed HDR format**: `PixelFormat` stops at `RGBA16_SFLOAT` (8 B/px) and `RGBA32_SFLOAT` (16 B/px). Mobile TBDR GPUs typically cap on-chip tile color storage at 32 B/px; using 4 B/px `R11G11B10_UFLOAT` halves HDR memory traffic and fits Water/deferred tile budgets comfortably.
2. **Mandatory `LoadOp::CLEAR` on fullscreen passes**: `GraphCullingAndLifetimes.cpp` currently marks a color attachment as defined only when `att.store == StoreOp::STORE && att.load != LoadOp::DONT_CARE`. Consequently, every fullscreen triangle pass (ToneMap, Bloom, SkyProbe, GI, VCT relight/filter, GTAO, SSR, SceneCopy, TSAA, TextureToScreen, Weather volume integrate, Water scene copy, and non-TBDR ping-pong) must specify `LoadOp::CLEAR`, issuing unnecessary tile/memory clears before overwriting every pixel.
3. **Vulkan TBDR `AUTO` misses RenderPass2 tile local read**: `NegotiateVulkanDevice` enables `Dynamic Rendering` whenever supported, even on mobile TBDR GPUs (which expose `VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT`) that lack `VK_KHR_dynamic_rendering_local_read`. On such devices `UpdateDeviceCaps()` sets `tileLocalRead = !dynamicRenderingEnabled || dynamicRenderingLocalRead`, which becomes `false`, forcing off-chip DRAM spills instead of on-chip RenderPass2 subpasses.
4. **No Vulkan `VkPipelineCache`**: `VulkanGraphicsPipeline::Init` and `VulkanComputePipeline::Init` pass `VK_NULL_HANDLE` as the pipeline cache parameter to `vkCreateGraphicsPipelines` and `vkCreateComputePipelines`, forfeiting driver-internal shader/PSO deduplication and cache reuse across pipeline creations.

## Goals / Non-Goals

**Goals:**
- Support `PixelFormat::R11G11B10_UFLOAT` end-to-end across `Aurora.RHI.Interface`, RDG validation/binding checks, `RenderPassPlanner`, Vulkan, DX12, Metal, `MockRenderBackend`, and `WaterRenderFeature` tile-budget accounting.
- Support explicit, verified `FrameRasterPass::fullCoverage` color-attachment definition semantics for `LoadOp::DONT_CARE` without loosening safety on partial-scissor, blended, masked, depth-tested, empty-draw, indirect-draw, or depth-attachment passes.
- Automatically select Vulkan `RenderPass2` on TBDR hardware (`VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT`) lacking `VK_KHR_dynamic_rendering_local_read` when `VulkanConfig::preferRenderPassOnTbdr` is enabled, while preserving explicit desktop/test overrides.
- Provide a device-owned `VkPipelineCache` in `VulkanDevice` used by all graphics and compute pipeline creations and cleanly destroyed during `VulkanDevice` teardown.
- Switch unconditional full-screen overwrite passes in Aurora, Weather, and Water to `LoadOp::DONT_CARE`.

**Non-Goals:**
- Switching scene HDR render targets (`SceneBlackboard::hdrFormat`) or Bloom/TSAA/GI targets to `R11G11B10_UFLOAT` (deferred to Change 2 & Change 3).
- Disk serialization of `VkPipelineCache` blobs across process restarts (in-process driver pipeline cache only in this change).
- Shader-level Frame Pre-Exposure, Bloom/ToneMap merging, or PC/Mobile pipeline profile splitting (deferred to Change 2 & Change 3).

## Decisions

### 1. `PixelFormat::R11G11B10_UFLOAT` Placement, Metadata & Shader Binding Parity
- **Enum placement**: Add `R11G11B10_UFLOAT` immediately before `PixelFormat::MAX` in `engine/aurora/rhi/interface/include/aurora/rhi/Core.h`. Appending before `MAX` preserves all existing numeric enum values (zero breakage for serialized `ImageAssetData` or tests).
- **`FORMAT_INFO_TABLE` (`Core.cpp`)**: Entry `{3, 4, 1, 1, false, false, false}` (`components = 3`, `blockSize = 4`, `blockWidth = 1`, `blockHeight = 1`, `compressed = false`, `hasDepth = false`, `hasStencil = false`). Because `RenderPassPlanner::AttachmentTileBytes` and `EstimateImageLogicalBytes` read `GetImageFormatInfo(format).blockSize`, tile budgets and transient sizing work automatically with 4 B/px.
- **RDG color & shader component validation**:
  - Add `PixelFormat::R11G11B10_UFLOAT` to `rdg_detail::IsColorAttachmentFormat` (`GraphAnalysisInternal.h`).
  - In `GraphCullingAndLifetimes.cpp` raster `SAMPLED_IMAGE` validation and compute `SAMPLED_IMAGE` validation: hardware sampling of 3-component float color formats (`R11G11B10_UFLOAT`) returns a 4-component float vector `(R, G, B, 1.0)` matching standard `Texture2D<float4>` declarations (`components == 4`). Therefore, when `format == PixelFormat::R11G11B10_UFLOAT` and `resource->texture.scalarType == ShaderScalarType::FLOAT`, allow `resource->texture.components == 3 || resource->texture.components == 4` for `SAMPLED_IMAGE` in both raster and compute passes (matching `INPUT_ATTACHMENT`, which already accepts `components == expectedComponents || components == 4`). Reject non-float scalar types or other mismatched component counts (e.g., `components == 1` or `2`). Compute `STORAGE_IMAGE` retains exact component matching (`components == expectedComponents`, and hardware capability validation rejects unsupported storage formats).
  - In `FrameBindings.cpp` (`ValidateFrameFormatFeatures`): `R11G11B10_UFLOAT` is NOT a 32-bit float format, so it is excluded from the 32-bit linear-filter restriction (linear filtering is standard on Vulkan/DX12/Metal), while normal `PixelFormatFeatureFlagBit::BLEND` checks still apply automatically.
- **Backend mappings & capability checks**:
  - Vulkan (`VulkanConversion.cpp`): `VK_FORMAT_B10G11R11_UFLOAT_PACK32` (matches standard R-low, G-mid, B-high bit layout in Vulkan for `DXGI_FORMAT_R11G11B10_FLOAT` / `MTLPixelFormatRG11B10Float`). In `VulkanGraphResources.cpp`, include `desc.format != PixelFormat::R11G11B10_UFLOAT` in the `GetImageFormatProperties2D` whitelist.
  - DX12 (`D3D12Conversion.cpp`): `DXGI_FORMAT_R11G11B10_FLOAT`. In `D3D12GraphResources.cpp`, include `desc.format == PixelFormat::R11G11B10_UFLOAT` in the format-support probe condition.
  - Metal (`MetalFormat.h`): `case PixelFormat::R11G11B10_UFLOAT: return MTLPixelFormatRG11B10Float;`.
  - `VulkanDevice::cachedFormatFeatures`, `D3D12Device::cachedFormatFeatures`, and `MockRenderBackend` already size arrays by `static_cast<size_t>(PixelFormat::MAX)` and validate `< PixelFormat::MAX`.

### 2. `FrameRasterPass::fullCoverage` & `LoadOp::DONT_CARE` Verification Contract
- **Graph data field**: Add `bool fullCoverage = false;` to `FrameRasterPass` in `engine/aurora/rhi/interface/include/aurora/rdg/FrozenFrameGraph.h`.
- **Exact definition rule in `GraphCullingAndLifetimes.cpp`**:
  Define a pure helper `DoesFullCoverageDefineColor(const FrameRasterPass &raster, uint32_t colorIndex, Extent2D extent, PixelFormat format) noexcept` returning `true` if and only if:
  1. `raster.fullCoverage == true`, AND
  2. `!raster.draws.empty()`, AND
  3. At least one draw `draw` in `raster.draws` satisfies ALL of:
     - Direct draw only (`!draw.indirect.has_value()`), with non-zero triangle count (`draw.indexed ? (draw.indexed->command.indexCount >= 3 && draw.indexed->command.instanceCount >= 1) : (draw.command.vertexCount >= 3 && draw.command.instanceCount >= 1)`).
     - Full attachment scissor: `(draw.scissor.extent.width == 0 && draw.scissor.extent.height == 0)` OR `(draw.scissor.offset.x == 0 && draw.scissor.offset.y == 0 && draw.scissor.extent.width == extent.width && draw.scissor.extent.height == extent.height)`.
     - No color blending and full channel coverage on attachment `colorIndex`: `const auto &blend = ResolveDrawBlendState(draw, colorIndex);` satisfies `!blend.blendEn` and `(blend.writeMask & requiredMask) == requiredMask`, where `requiredMask = static_cast<uint8_t>((1u << std::min<uint32_t>(GetImageFormatInfo(format).components, 4u)) - 1u)`.
     - Depth test disabled (`!draw.depth.test`).
- **Usage in `CollectAccess(const FrameRasterPass &, Accesses &)`**:
  - Color `access.defines`: `if (att.store == StoreOp::STORE && (att.load != LoadOp::DONT_CARE || DoesFullCoverageDefineColor(raster, i, extent, desc.format))) access.defines.push_back(image);`
  - MSAA color resolve (`att.resolve`): allow `att.load == LoadOp::DONT_CARE` if and only if `DoesFullCoverageDefineColor(raster, i, extent, desc.format)` is `true` (rejecting undefined resolve sources otherwise).
  - Depth attachment: unchanged (`depth.store == StoreOp::STORE && depth.load != LoadOp::DONT_CARE`). Depth with `LoadOp::DONT_CARE` never defines depth contents even when `raster.fullCoverage == true`.
- **Builders & `FrameSubpassChain`**:
  - `FrameGraphDeclarations::Fullscreen(FrameRasterPass pass)` (`IRenderFeature.h`) and `FrameGraphBuilder::Fullscreen(FrameRasterPass pass)` (`FrameGraphBuilder.cpp`): after `ValidateFullscreenPass(pass)` succeeds, set `pass.fullCoverage = true;` before delegating to `Raster(std::move(pass))`.
  - `FrameSubpassChain` (`FrameSubpassChain.{h,cpp}`): add an overload `FrameSubpassChain(FrameGraphBuildContext &context, BackendCapabilities capabilitiesOverride) noexcept` alongside the existing 1-argument constructor (which delegates using `context.GetBackendCapabilities()`), so features that gate TBDR subpass execution on a per-feature tile-byte budget can pass effective capabilities cleanly without shader/graph mismatch.
  - `FrameSubpassChain::FlushCurrentSubpass()` (`FrameSubpassChain.cpp`): when `current.allFullscreen && !pass.draws.empty()`, set `pass.fullCoverage = true;`. On the non-TBDR `readWrite` ping-pong path where `fullCover` holds, if the ping-pong attachment has at least one direct draw with `!blendEn`, full writeMask for `desc->format`, and `!depth.test`, set `out.load = LoadOp::DONT_CARE;`; otherwise keep `out.load = LoadOp::CLEAR;`.
- **Production fullscreen pass migration (`LoadOp::CLEAR` -> `LoadOp::DONT_CARE`)**:
  - `PostProcessStage.cpp`: `scene.tonemap`.
  - `SceneBloomRenderer.cpp`: `RunFullscreen` (prefilter, downsample, upsample, anamorphic blur/combine, composite).
  - `SceneEnvironmentRenderer.cpp`: `BuildLookup` (when `active == true`, removing unused `pass.clear` on the fullscreen branch; the inactive `ClearImagePass` branch stays unchanged) and `BuildSkyEnvironment` (`scene.sky.radiance`, `scene.sky.diffuse`, `scene.sky.specular`).
  - `SceneGiRenderer.cpp`: `scene.gi.trace`, `scene.gi.cache`, `scene.gi.integrate` (both MRT attachments).
  - `SceneVctRenderer.cpp`: `scene.vct.relight` and `scene.vct.filter` (full-extent single-rect passes submitted via `Fullscreen` with `LoadOp::DONT_CARE`; `scene.vct.voxelize` and sparse multi-rect `scene.vct.pack` keep `LOAD`/`CLEAR`).
  - `ScenePostProcessRenderer.cpp`: `scene.gtao`, `scene.gtao.composite`, `scene.ssr`.
  - `SceneTransparentRenderer.cpp`: `scene.color.copy`.
  - `SceneTsaaRenderer.cpp`: `scene.tsaa.resolve` (both MRT attachments), `scene.tsaa.statistics`, `scene.tsaa.debug`, `scene.tsaa.sharpen`.
  - `TextureToScreenFeature.cpp`: fullscreen pass (`pass.load = LoadOp::DONT_CARE`).
  - `EnvironmentRenderFeature.cpp`: `weather.volume.integrate` (both MRT attachments, via `Fullscreen` with `LoadOp::DONT_CARE`) and `!blend && !physical` branch in `render(...)`; blended `weather.transmittance` / `weather.scattering` / `weather.analytic` / `weather.tsaa.reactive` MUST keep `LoadOp::LOAD`.
  - `WaterRenderFeature.cpp`: `water.scene.copy` (`copyPass.load = aurora::LoadOp::DONT_CARE`).
  - `SceneHighlightRenderer.cpp` (`scene.highlight.outline`) blends over `target.color` and MUST keep `LoadOp::LOAD`.

### 3. Vulkan TBDR `RenderPass2` Negotiation & Device-Owned `VkPipelineCache`
- **`VulkanConfig` (`VulkanConfig.h`)**:
  - Add `bool preferRenderPassOnTbdr = true;` while preserving all existing fields and defaults (`dynamicRendering = true`, `allowSynchronization2 = true`, etc.).
- **`NegotiateVulkanDevice` (`VulkanDeviceCapabilities.h`)**:
  - Extend signature with trailing defaulted parameter `bool hasMemorylessAttachment = false` (source-compatible with existing 5- and 6-argument call sites).
  - Probe `localReadSupported` independently of `config.dynamicRendering` and TBDR preference:
    ```cpp
    const bool localReadSupported =
        result.dynamicRenderingSupported && queryLocalRead && result.localRead.dynamicRenderingLocalRead == VK_TRUE;
    const bool preferRenderPass = config.preferRenderPassOnTbdr && hasMemorylessAttachment && !localReadSupported;
    result.dynamicRendering = config.dynamicRendering && result.dynamicRenderingSupported && !preferRenderPass;
    result.rendering.dynamicRendering = result.dynamicRendering ? VK_TRUE : VK_FALSE;
    result.dynamicRenderingLocalRead = result.dynamicRendering && localReadSupported;
    result.localRead.dynamicRenderingLocalRead = result.dynamicRenderingLocalRead ? VK_TRUE : VK_FALSE;
    ```
  - Because `needDynamicRenderingExt = !core13 && result.dynamicRendering` and pNext chaining checks `if (result.dynamicRendering)`, choosing `RenderPass2` via `preferRenderPass` cleanly omits `VK_KHR_dynamic_rendering` / `VkPhysicalDeviceDynamicRenderingFeatures` while keeping `result.dynamicRenderingSupported == true` for diagnostics.
  - In `VulkanDevice::CreateDevice()`, `memoryProperties` is already populated in `OnInit()` before `CreateDevice()`. Compute `hasMemorylessAttachment` by checking `memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT` and pass it to `NegotiateVulkanDevice(...)`. `UpdateDeviceCaps()` then automatically derives `supportsTileLocalRead = !dynamicRenderingEnabled || dynamicRenderingLocalRead == true`.
- **Device-Owned `VkPipelineCache`**:
  - Add `PFN_vkCreatePipelineCache vkCreatePipelineCache = nullptr;` and `PFN_vkDestroyPipelineCache vkDestroyPipelineCache = nullptr;` to `VulkanDeviceFunctions` and load them in `LoadDeviceFunctions` (`VulkanFunctions.{h,cpp}`).
  - Add `VkPipelineCache vkPipelineCache = VK_NULL_HANDLE;` and `VkPipelineCache GetVkPipelineCache() const noexcept { return vkPipelineCache; }` to `VulkanDevice` (distinct from the existing C++ `FramePipelineCache pipelineCache` member).
  - In `VulkanDevice::CreateDevice()`, after `LoadDeviceFunctions`, if `deviceFn.vkCreatePipelineCache != nullptr`, create `vkPipelineCache` with default `VkPipelineCacheCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO}`. If creation fails, log a warning and leave `vkPipelineCache = VK_NULL_HANDLE` (non-fatal graceful fallback).
  - In `VulkanDevice::~VulkanDevice()`, destroy `vkPipelineCache` via `deviceFn.vkDestroyPipelineCache` AFTER `pipelineCache.Clear()` and `computePipelineCache.Clear()`, and BEFORE `vkDestroyDevice`.
  - In `VulkanGraphicsPipeline::Init` and `VulkanComputePipeline::Init` (`VulkanPipelineState.cpp`), pass `device.GetVkPipelineCache()` instead of `VK_NULL_HANDLE`.

### 4. Water TBDR Tile-Budget Accounting
- In `engine/water/render/src/WaterRenderFeature.cpp`: compute `stageColorBytes` from `aurora::GetImageFormatInfo(stageColorFormat).blockSize` where `stageColorFormat = colorDesc ? colorDesc->format : aurora::PixelFormat::UNDEFINED` (falling back to `16u` whenever `colorDesc` is absent or `blockSize == 0`), so `R11G11B10_UFLOAT` (and `RGBA8_*`/`BGRA8_*`) accounts for `4u` B/px, `RGBA16_SFLOAT` accounts for `8u` B/px, and `RGBA32_SFLOAT` or unknown/missing descriptors conservatively account for `16u` B/px. With `waterSurfaceData` (8) + `waterBodyAux` (4) + `waterClipDepth` (4) + `R11G11B10_UFLOAT` `stage.color` (4) + optional `temporalResponse` (4) = 20–24 B/px <= 32 B/px, mobile TBDR GPUs stay in `useTileLocalRead == true`.
- Construct `WaterRenderFeature`'s `FrameSubpassChain` with effective capabilities matching `useTileLocalRead` (`chainCaps.supportsTileLocalRead = useTileLocalRead; chainCaps.supportsDepthTileLocalRead = chainCaps.supportsDepthTileLocalRead && useTileLocalRead;`), so whenever tile-budget overflow disables `useTileLocalRead`, both shader variants (`AURORA_TILE_LOCAL_READ=0`) AND `FrameSubpassChain` lowering (dense color slots, zero `inputAttachments`, `SAMPLED` reads) stay 100% consistent.

## Risks / Trade-offs

- **Risk**: A shader submitted via `Fullscreen` with `LoadOp::DONT_CARE` might unexpectedly `discard;` fragments, leaving undefined pixels.
  - **Mitigation**: Audited every `.slang` shader across Aurora, Weather, and Water for `discard;`. Only `Decal.slang`, `Environment.slang` (`FSReactive`), `WaterDepth.slang`, and `WaterSurface.slang` contain `discard;`, and every single one of those passes uses `LoadOp::LOAD` or `LoadOp::CLEAR` (never `DONT_CARE`).
- **Risk**: A caller manually setting `FrameRasterPass::fullCoverage = true` alongside blending, depth test, partial scissor, writeMask masking, empty draws, or indirect draws could bypass uninitialized-image validation.
  - **Mitigation**: `DoesFullCoverageDefineColor` enforces every condition explicitly in `AnalyzeFrameGraph`; any violation keeps the attachment non-defining so downstream reads/exports fail validation with undefined contents.
- **Risk**: `VulkanDevice::vkPipelineCache` destruction order relative to cached `VkPipeline` objects could trigger Vulkan validation layer errors.
  - **Mitigation**: Destroy `vkPipelineCache` strictly after `WaitIdle()`, `pipelineCache.Clear()`, and `computePipelineCache.Clear()`, and before `vkDestroyDevice`.
