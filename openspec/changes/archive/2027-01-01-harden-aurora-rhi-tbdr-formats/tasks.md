## 1. Blind Tests (Test Author — Isolated Red Phase)

- [x] 1.1 Write high-density RHI CPU blind tests covering `PixelFormat::R11G11B10_UFLOAT` (`GetImageFormatInfo`, Vulkan/DX12 format mapping, `IsColorAttachmentFormat`, `ResolveRasterAttachmentView`, `SAMPLED_IMAGE`/`INPUT_ATTACHMENT`/compute sampling with `float3`/`float4` vs invalid scalar/component rejections, `ValidateFrameFormatFeatures` linear filtering & blend check, `RenderPassPlanner` 4 B/px tile budget), `FrameRasterPass::fullCoverage` + `LoadOp::DONT_CARE` positive/negative/MSAA-resolve/depth invariants, and `NegotiateVulkanDevice` TBDR `preferRenderPassOnTbdr` matrix.
- [x] 1.2 Write high-density Core/Pipeline/Water CPU blind tests covering `FrameGraphBuilder::Fullscreen`, `FrameGraphDeclarations::Fullscreen`, `FrameSubpassChain` non-TBDR ping-pong `LoadOp::DONT_CARE` + `fullCoverage`, production fullscreen pass `LoadOp::DONT_CARE` behavior, and `WaterRenderFeature` 32 B/px TBDR tile-budget behavior for `R11G11B10_UFLOAT` vs `RGBA32_SFLOAT` plus `water.scene.copy` `LoadOp::DONT_CARE`.
- [x] 1.3 Physically isolate all blind test files out of the workspace before Implementer begins.

## 2. RHI Core, RDG Validation & Backend Formats (Implementer)

- [x] 2.1 Add `PixelFormat::R11G11B10_UFLOAT` immediately before `PixelFormat::MAX` in `engine/aurora/rhi/interface/include/aurora/rhi/Core.h` and add `{3, 4, 1, 1, false, false, false}` to `FORMAT_INFO_TABLE` in `engine/aurora/rhi/interface/src/Core.cpp`.
- [x] 2.2 Add `PixelFormat::R11G11B10_UFLOAT` to `IsColorAttachmentFormat` (`GraphAnalysisInternal.h`), accept 3-component float (`Texture2D<float3>` / `SubpassInput<float3>`) in `IsRasterResourceSupported` (`GraphBindingChecker.cpp`), and permit 3- or 4-component `ShaderScalarType::FLOAT` `SAMPLED_IMAGE` bindings for `R11G11B10_UFLOAT` in raster and compute passes in `GraphCullingAndLifetimes.cpp`.
- [x] 2.3 Map `PixelFormat::R11G11B10_UFLOAT` in Vulkan (`VulkanConversion.cpp` -> `VK_FORMAT_B10G11R11_UFLOAT_PACK32`, `VulkanGraphResources.cpp` probe whitelist), DX12 (`D3D12Conversion.cpp` -> `DXGI_FORMAT_R11G11B10_FLOAT`, `D3D12GraphResources.cpp` probe whitelist), and Metal (`MetalFormat.h` -> `MTLPixelFormatRG11B10Float`).
- [x] 2.4 Add `bool fullCoverage = false;` to `FrameRasterPass` (`FrozenFrameGraph.h`) and implement `DoesFullCoverageDefineColor` in `GraphCullingAndLifetimes.cpp` for color `access.defines` and MSAA color-resolve validation while keeping depth `LoadOp::DONT_CARE` non-defining.

## 3. Vulkan TBDR Negotiation & Device-Owned VkPipelineCache (Implementer)

- [x] 3.1 Add `bool preferRenderPassOnTbdr = true;` to `VulkanConfig` (`VulkanConfig.h`) and extend `NegotiateVulkanDevice` (`VulkanDeviceCapabilities.h`) with trailing `bool hasMemorylessAttachment = false` to select `RenderPass2` on TBDR devices lacking `VK_KHR_dynamic_rendering_local_read`.
- [x] 3.2 Detect `VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT` in `VulkanDevice::CreateDevice()` and pass `hasMemorylessAttachment` to `NegotiateVulkanDevice(...)`.
- [x] 3.3 Load `vkCreatePipelineCache` / `vkDestroyPipelineCache` (`VulkanFunctions.{h,cpp}`), create and expose `VkPipelineCache vkPipelineCache` (`GetVkPipelineCache()`) in `VulkanDevice`, destroy it after clearing pipeline caches and before `vkDestroyDevice`, and pass it into `vkCreateGraphicsPipelines` and `vkCreateComputePipelines` (`VulkanPipelineState.cpp`).

## 4. Fullscreen `LoadOp::DONT_CARE` & Water Tile-Budget Adoption (Implementer)

- [x] 4.1 Set `pass.fullCoverage = true` in `FrameGraphDeclarations::Fullscreen` (`IRenderFeature.h`), `FrameGraphBuilder::Fullscreen` (`FrameGraphBuilder.cpp`), and `FrameSubpassChain::FlushCurrentSubpass()` (`FrameSubpassChain.cpp`), add the `FrameSubpassChain(context, capabilitiesOverride)` overload, and emit `LoadOp::DONT_CARE` for eligible full-cover non-TBDR ping-pong attachments.
- [x] 4.2 Switch unconditional fullscreen overwrite passes to `LoadOp::DONT_CARE` in `PostProcessStage.cpp`, `SceneBloomRenderer.cpp`, `SceneEnvironmentRenderer.cpp`, `SceneGiRenderer.cpp`, `SceneVctRenderer.cpp` (`relight`/`filter`), `ScenePostProcessRenderer.cpp`, `SceneTransparentRenderer.cpp`, `SceneTsaaRenderer.cpp`, `TextureToScreenFeature.cpp`, `EnvironmentRenderFeature.cpp` (`weather.volume.integrate` and non-blended path), and `WaterRenderFeature.cpp` (`water.scene.copy`).
- [x] 4.3 Update `WaterRenderFeature.cpp` tile-budget `stageColorBytes` calculation to use `GetImageFormatInfo(stageColorFormat).blockSize` (conservative `16u` fallback when descriptor is absent or `blockSize == 0`, recognizing `R11G11B10_UFLOAT` as 4 B/px) and pass `useTileLocalRead`-gated capabilities into `FrameSubpassChain`.

## 5. Verification, GPU Suite & Static Audits

- [x] 5.1 Restore blind tests, build, and pass all CPU tests (`Aurora.RHI.CpuTest`, `Aurora.CoreTest`, `Aurora.PipelineTest`, `Weather.RenderTest`, `Water.RenderTest`, `Aurora.Renderer.ResourceTest`).
- [x] 5.2 Build and pass native GPU tests on Vulkan (Dynamic Rendering & RenderPass2) and DX12 (`Aurora.RHITest`, `Aurora.Core.GpuTest`, `Aurora.Pipeline.GpuTest`, `Weather.NativeTest`, `Water.NativeTest`, `Aurora.Renderer.GpuSubmissionTest`).
- [x] 5.3 Verify `clang-format --dry-run -Werror`, ASCII/coding-rule checks, `python/tests/test_shader_headers.py`, `python/tests/test_cmake_source_ownership.py`, and `openspec validate harden-aurora-rhi-tbdr-formats`.
