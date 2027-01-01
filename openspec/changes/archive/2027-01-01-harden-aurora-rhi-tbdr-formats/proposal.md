## Why

Aurora's RHI and renderer currently lack a 32-bit packed HDR color format (`R11G11B10_UFLOAT`) needed to halve HDR render-target bandwidth and fit mobile TBDR tile budgets, force every full-screen raster pass to issue `LoadOp::CLEAR` because `AnalyzeFrameGraph` does not recognize full-coverage `LoadOp::DONT_CARE` color overwrites as defining attachment contents, create Vulkan pipelines with `VK_NULL_HANDLE` instead of a device-owned `VkPipelineCache`, and leave Vulkan `AUTO` on TBDR GPUs without `VK_KHR_dynamic_rendering_local_read` on Dynamic Rendering instead of `RenderPass2`. Hardening these RHI/TBDR/format primitives first establishes a clean, tested foundation before Frame Pre-Exposure HDR upgrades and the PC/Mobile pipeline split.

## What Changes

- **RHI Packed HDR Format (`PixelFormat::R11G11B10_UFLOAT`)**:
  - Add `PixelFormat::R11G11B10_UFLOAT` immediately before `PixelFormat::MAX` in `aurora/rhi/Core.h` with `FORMAT_INFO_TABLE` metadata (`components = 3`, `blockSize = 4`, `1x1` uncompressed, non-depth/stencil) and full backend mappings (`VK_FORMAT_B10G11R11_UFLOAT_PACK32`, `DXGI_FORMAT_R11G11B10_FLOAT`, `MTLPixelFormatRG11B10Float`), capability probing, and color-attachment/clear/sampling support (permitting `Texture2D<float4>` 4-component float shader bindings for 3-component `R11G11B10_UFLOAT` sampled images in both raster and compute, alongside existing input-attachment 4-component parity).
- **Full-Coverage Fullscreen `LoadOp::DONT_CARE` Semantics**:
  - Add `bool fullCoverage = false;` to `FrameRasterPass`.
  - Extend `AnalyzeFrameGraph` so a color attachment with `StoreOp::STORE` and `LoadOp::DONT_CARE` defines its subresource (and satisfies MSAA color-resolve source definition) when and only when `raster.fullCoverage == true` and at least one direct draw in `raster.draws` covers the full attachment extent (zero scissor or exact `{0, 0, extent}`), disables blending (`!blendEn`), writes all format color channels, and disables depth testing (`!depth.test`). Depth attachments with `LoadOp::DONT_CARE` remain non-defining.
  - Set `pass.fullCoverage = true` in `FrameGraphDeclarations::Fullscreen`, `FrameGraphBuilder::Fullscreen`, and full-cover non-TBDR ping-pong fallback paths in `FrameSubpassChain` (switching eligible ping-pong attachments to `LoadOp::DONT_CARE`).
  - Switch unconditional full-screen overwrite passes across Aurora pipeline, Weather volume integration, and Water scene-copy from `LoadOp::CLEAR` to `LoadOp::DONT_CARE` (preserving `LoadOp::LOAD` on blended/partial passes and `LoadOp::CLEAR` on sparse sub-rect passes such as `scene.vct.pack`).
- **Vulkan TBDR `RenderPass2` Negotiation & Device-Owned `VkPipelineCache`**:
  - Add `bool preferRenderPassOnTbdr = true;` to `VulkanConfig` and extend `NegotiateVulkanDevice` with trailing `bool hasMemorylessAttachment = false` (populated in `VulkanDevice::CreateDevice` from `VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT`). On TBDR devices lacking `VK_KHR_dynamic_rendering_local_read`, negotiation selects `RenderPass2` (`dynamicRendering == false`, `dynamicRenderingSupported == true`, enabling `supportsTileLocalRead` via RenderPass2) unless `preferRenderPassOnTbdr == false`.
  - Load `vkCreatePipelineCache` / `vkDestroyPipelineCache`, create a device-owned `VkPipelineCache` in `VulkanDevice::CreateDevice` (exposed via `GetVkPipelineCache()`), pass it into both `vkCreateGraphicsPipelines` and `vkCreateComputePipelines`, and destroy it after clearing pipeline caches and before `vkDestroyDevice`.
- **Water TBDR Tile Budget Recognition**:
  - Update `WaterRenderFeature` tile-budget accounting to recognize `PixelFormat::R11G11B10_UFLOAT` (and other 4-byte color formats) as 4 bytes/pixel via `GetImageFormatInfo(format).blockSize` instead of falling back to 16 bytes/pixel, and switch `"water.scene.copy"` to `LoadOp::DONT_CARE`.

## Capabilities

### New Capabilities

### Modified Capabilities
- `aurora-rhi`: Add `PixelFormat::R11G11B10_UFLOAT` across core/RDG/Vulkan/DX12/Metal, add `FrameRasterPass::fullCoverage` `LoadOp::DONT_CARE` definition validation in `AnalyzeFrameGraph`, add Vulkan TBDR `preferRenderPassOnTbdr` negotiation to `RenderPass2`, and add device-owned `VkPipelineCache` for graphics/compute pipeline creation.
- `aurora-renderer`: Mark `Fullscreen` and eligible non-TBDR `FrameSubpassChain` ping-pong passes with `fullCoverage = true` and switch unconditional fullscreen overwrite passes from `LoadOp::CLEAR` to `LoadOp::DONT_CARE`.
- `water`: Recognize `PixelFormat::R11G11B10_UFLOAT` (4 B/px) in `WaterRenderFeature` TBDR tile-budget evaluation and use `LoadOp::DONT_CARE` for `"water.scene.copy"`.

## Impact

- Affected modules: `Aurora.RHI.Interface`, `Aurora.RHI.Static`, `Aurora.FrameBackend.Static`, `Aurora.Vulkan`, `Aurora.DX12`, `Aurora.Metal`, `Aurora.Core.Static`, `Aurora.Pipeline.Static`, `Weather.Render.Static`, `Water.Render.Static`.
- Backward compatibility: `PixelFormat::R11G11B10_UFLOAT` is appended immediately before `PixelFormat::MAX` so existing serialized enum values do not shift. `FrameRasterPass::fullCoverage` defaults to `false` and `VulkanConfig::preferRenderPassOnTbdr` defaults to `true`; `NegotiateVulkanDevice`'s `hasMemorylessAttachment` parameter defaults to `false`.
- No new third-party dependencies, no shader ABI changes, and no new module links.
