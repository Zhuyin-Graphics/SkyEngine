## Why

Aurora currently runs a single desktop-oriented `SceneRenderPipeline` configuration across all platforms: it always binds GI/VCT sampling slots in built-in PBR shaders (`Lit.slang`, `LitPbr.slang`, `Transparent.slang`, `BuildingFacade.slang`), prepares GI/VCT/GTAO/SSR/Hi-Z/anamorphic bloom resources whenever scene settings enable them, allocates 4-cascade `2048x2048` D32 shadow atlases and 9-tap Vogel-disk PCF, and unconditionally allocates `RGBA16_SFLOAT` (8 B/px) HDR scene color and bloom render targets.

On mobile TBDR GPUs (Android, iOS, HarmonyOS), this wastes tile memory (pushing Water and HDR passes past the 32 B/px on-chip budget), burns external DRAM bandwidth on unnecessary depth prepasses and sampled depth buffers, compiles unused GI/VCT/GTAO/SSR/anamorphic shaders, and consumes 9 of the 16 Vulkan 1.1 fragment sampled-image slots on Set 0 alone. Splitting Aurora cleanly into **Desktop** and **Mobile** execution profiles gives mobile targets a lean Forward PBR + lightweight post-process path (direct CSM shadows + clustered lights + Sky IBL + bounded Bloom + ToneMap, without GI/GTAO/SSR/DepthPrepass) while preserving 100% behavioral parity for Desktop.

## What Changes

- **Explicit Pipeline Profile & Capability Probing (L0 / RHI / L2)**:
  - Add `bool supportsR11G11B10ColorTarget = false` to `BackendCapabilities`, populated in `RhiRenderBackendBase::InitBase` when `Device::GetFormatFeatureFlags(PixelFormat::R11G11B10_UFLOAT)` supports `COLOR | BLEND | SAMPLE | SAMPLE_FILTER` (and enabled by default in `MockRenderBackendConfig`).
  - Add `ScenePipelineProfile` (`AUTO`, `DESKTOP`, `MOBILE`, `END`), `IsValidScenePipelineProfile`, `IsMobileTargetPlatform`, and `ResolveScenePipelineProfile` to `RendererTypes.h` (L0). `AUTO` resolves to `MOBILE` on mobile OS targets (`SKY_PLATFORM_ANDROID`, `SKY_PLATFORM_IOS`, `SKY_PLATFORM_OHOS`) and `DESKTOP` on desktop OS targets (Windows, Linux, macOS including Apple Silicon desktops).
  - Propagate `pipelineProfile` through `RendererInitInfo` -> `FrameOrchestratorInit` -> resolved `RendererInfo` (rejecting `>= END` fail-closed), expose `FrameFeaturePrepareContext::GetBackendCapabilities()` (defaulting to `{}`), expose `pipelineProfile` on `SceneStageViewContext`, and add `--aurora-pipeline <auto|desktop|mobile>` CLI parsing in `AuroraModule`.
- **`AURORA_MOBILE_PROFILE` Pipeline Shader Variant**:
  - Add `"AURORA_MOBILE_PROFILE"` (`bool`, default `false`) to `engine/aurora/assets/shaders/aurora/config/pipeline_variants.json` and add `AppendPipelineProfileVariants` to `GlobalVariantLayout`.
  - Extend `ScenePipelineRequests(schema, profile = ScenePipelineProfile::DESKTOP)` so `SceneMaterialResolver` (L4) and `AssetTool` `ShaderUsageEmitter` emit the active profile's pipeline variant without doubling compile cost per platform, and add mobile variants for `Lit.slang`, `LitPbr.slang`, `Transparent.slang`, and `BuildingFacade.slang` to `engine/aurora/resources.json`.
  - Guard GI/VCT includes and `SampleSceneGi` / `gSceneGi` accesses with `#if !AURORA_MOBILE_PROFILE` in `Lit.slang`, `LitShading.slang`, `LitPbr.slang`, `Transparent.slang`, and `BuildingFacade.slang` (reducing Set 0 sampled images from 9 to 6 and stripping `gSceneGi`/`gGiIrradiance`/`gGiDistance`/`gGiVctVolume`/`gGiSampler` on Mobile), and use a 4-tap IGN-rotated Vogel-disk PCF under `#if AURORA_MOBILE_PROFILE` in `ShadowSampling.slang` (keeping Desktop's 9-tap PCF unchanged).
- **Desktop vs Mobile `SceneRenderPipeline` Budgets & Stage Execution (L3)**:
  - Add `ScenePipelineBudgets` and `ResolveScenePipelineBudgets` in `SceneBlackboard.h` and `ScenePipelineProfile profile = ScenePipelineProfile::AUTO` in `SceneRenderPipelineConfig`, plus a `RegisterScenePass` overload taking `SceneRenderPipelineConfig`.
  - **Mobile profile** runs Forward PBR + lightweight post-process:
    - Forces Depth Prepass off (`enableDepthPrepass = false`, `tbdrSkipDepthPrepass = true`), skips `DEPTH_PREPASS` contributors, and omits `ImageUsageFlagBit::SAMPLED` on `sceneDepth` when no active mobile pass samples depth (enabling automatic TBDR memoryless depth derivation).
    - Skips GI/VCT completely in `Prepare` and `BuildView` (zero GI/VCT shaders, buffers, or passes even when shared scene settings set `gi.enabled = true`).
    - Skips GTAO, SSR, and Hi-Z `GpuOcclusionSystem` completely in `Prepare` and `BuildView`.
    - Caps CSM shadows via `ShadowCascadeLimits` to `<= 2` cascades and `<= 1024` resolution, allocating only `<= 2` atlas layers instead of 4.
    - Caps Bloom to `<= 4` mips, disables anamorphic bloom (skipping `FSAnamorphicBlur`/`FSAnamorphicCombine` shader compilation and passes), and keeps Bloom composited inside `ToneMap` with 8-bit IGN dithering.
    - Allocates HDR scene color, bloom pyramid, bloom fallback, and refractive `SceneCopy` as `PixelFormat::R11G11B10_UFLOAT` when `caps.supportsR11G11B10ColorTarget` is true (falling back cleanly to `PixelFormat::RGBA16_SFLOAT` otherwise).
  - **Desktop profile** retains 100% existing behavior (GI/VCT, GTAO, SSR, 4-cascade up to 4096 shadows, 5-mip anamorphic bloom, `RGBA16_SFLOAT` HDR, optional depth prepass skipped only on memoryless hardware).

## Capabilities

### New Capabilities

_(None — extends existing `aurora-rhi` and `aurora-renderer` capabilities.)_

### Modified Capabilities

- `aurora-rhi`: Add `BackendCapabilities::supportsR11G11B10ColorTarget` probed uniformly across native and mock backends, and add `AURORA_MOBILE_PROFILE` to `pipeline_variants.json` / `GlobalVariantLayout`.
- `aurora-renderer`: Split `SceneRenderPipeline` cleanly into Desktop vs Mobile execution profiles (`ScenePipelineProfile`, `ScenePipelineBudgets`, `--aurora-pipeline`, `AURORA_MOBILE_PROFILE` GI-free mobile PBR shaders, bounded mobile CSM/Bloom/HDR budgets, and zero-overhead Mobile Forward PBR execution).

## Impact

- **Affected modules**: `Aurora.RHI.Interface`, `Aurora.FrameBackend.Static`, `Aurora.FrameBackend.Mock.Static`, `Aurora.Renderer.Interface`, `Aurora.Core.Static`, `Aurora.Pipeline.Static`, `Aurora.Adaptor.Static`, `AssetTool`, and `engine/aurora/assets/shaders/`.
- **Layering & Compatibility**: Strictly respects L0–L4 one-way dependencies (no new dependencies, no new plugins, no `throw`/`try`/`catch`, no `dynamic_cast`, `END` sentinel on `ScenePipelineProfile`). All existing Desktop APIs, overloads, and tests retain 100% backward compatibility.
