## 1. OpenSpec & Design Alignment
- [x] 1.1 Audit Vulkan, DX12, Metal compilers, `+Y up` viewport/Y-flip sites, Slang push-constant reflection, and all 9 failing Vulkan DynamicRendering GPU tests
- [x] 1.2 Validate `refactor-aurora-core-phase2b-unified-backends` OpenSpec artifacts via `openspec validate`

## 2. Unified `+Y up` Negative Viewport Across All Backends
- [x] 2.1 Set `VulkanDevice::capability.clipSpaceYDown = false` and switch `EncodeVulkanDraws` to Vulkan 1.1 core negative viewport `{0, h, w, -h, 0, 1}`
- [x] 2.2 Remove `API::VULKAN` Y-flip branches in `FrameComposer`, `UiRenderFeature`, `SceneRenderFeature`, `SceneTransparentRenderer`, `SceneTsaaRenderer`, and `EnvironmentRenderFeature`
- [x] 2.3 Update test fixtures hardcoding old Vulkan unflipped `logicalToClip` / shadow polarity and audit low-level raw-NDC tests
- [x] 2.4 Add GPU pixel-parity and CCW backface-culling verification test across Vulkan (DynamicRendering + RenderPass2) and DX12

## 3. Cross-Backend Push Constants Reflection & Protocol
- [x] 3.1 Extend `PushConstantRange` with optional `nativeRegister` / `nativeSpace`, bump `ShaderReflection::kProtocolVersion`, and update `ShaderArtifact`, `ShaderCacheCodec`, and `ValidateFrameShader`
- [x] 3.2 Support `[[vk::push_constant]]` extraction in `SlangReflectionExtractor` across SPIR-V, DXIL, and MSL with unit tests in `Aurora.ShaderTest`

## 4. Unified `VulkanGraphCompiler` & Fix 9 DynamicRendering GPU Failures
- [x] 4.1 Create `VulkanBindingBackend.h` and `VulkanDescriptorSetBackend.cpp` (`IVulkanBindingBackend` seam + `VkDescriptorSet` dedup + `vkCmdPushConstants`)
- [x] 4.2 Create `VulkanGraphCompiler.{h,cpp}`, `VulkanDynamicScopeEmitter.cpp`, and `VulkanRenderPassScopeEmitter.cpp`, retiring duplicated `VulkanDynamicRenderingCompiler.cpp` and `VulkanRenderPassCompiler.cpp`
- [x] 4.3 Implement multi-segment secondary/inline `DynamicRasterStep` splitting with inter-segment attachment barrier (fixing all 9 `VulkanModes/.../0` parallel-fragment GPU failures while preserving single-scope serial & TBDR local-read fusion)
- [x] 4.4 Wire `VulkanDeviceFrameContext` onto `VulkanGraphCompiler` and emit inline `FramePushConstants` on Vulkan graphics & compute

## 5. Decompose `D3D12FrameCompiler` & Wire DX12 Push Constants
- [x] 5.1 Split `D3D12FrameCompiler.cpp` into `D3D12GraphInternal.h`, `D3D12GraphResources.cpp`, `D3D12PassLowering.cpp`, `D3D12FrameEncoder.cpp`, and thin `D3D12FrameCompiler.cpp`
- [x] 5.2 Implement 32-bit root constants in `D3D12RootSignature`, `D3D12Shader`, and `D3D12FrameEncoder`, plus draw-state deduplication (scissor, root tables, VB, IB), keeping `elidedStoreOps` accurate (`0`)
- [x] 5.3 Add cross-backend GPU push-constant raster & compute readback test verifying Vulkan and DX12 parity

## 6. Update `MetalFrameCompiler` Direct Binding Tables & Push Constants
- [x] 6.1 Update `MetalShader.{h,mm}` to resolve per-stage push-constant buffer slots from reflected `PushConstantRange`
- [x] 6.2 Replace per-group `MetalResourceGroup` + `DescriptorEncoder` allocation in `MetalFrameCompiler.{h,mm}` with flat direct Metal binding tables, per-slot state deduplication, and `setVertexBytes`/`setFragmentBytes`/`setBytes` push-constant emission

## 7. Full Verification & Confirmation Gate
- [x] 7.1 Run `openspec validate refactor-aurora-core-phase2b-unified-backends`, `python python/tests/test_cmake_source_ownership.py`, and ASCII-only check on all touched C/C++/ObjC++ files
- [x] 7.2 Reconfigure CMake and build all affected Aurora, Weather, Particle, Terrain, and Vegetation targets
- [x] 7.3 Run all CPU and GPU test suites and confirm `Aurora.Renderer.GpuSubmissionTest` passes with 0 failures (all 9 previously failing Vulkan DynamicRendering tests green)
- [x] 7.4 Present verification summary, archive readiness, and proposed commit message + file list to the user for explicit confirmation before archiving or committing
