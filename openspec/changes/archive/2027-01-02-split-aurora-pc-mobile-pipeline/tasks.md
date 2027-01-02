## 1. RHI Capability Probing & L0/L2 Profile Plumbing

- [x] 1.1 Add `bool supportsR11G11B10ColorTarget = false;` to `BackendCapabilities` (`engine/aurora/rhi/interface/include/aurora/backend/BackendTypes.h`), populate it in `RhiRenderBackendBase::InitBase` from `Device::GetFormatFeatureFlags(PixelFormat::R11G11B10_UFLOAT)` requiring `COLOR | BLEND | SAMPLE | SAMPLE_FILTER`, and set it `true` by default in `MockRenderBackendConfig`.
- [x] 1.2 Add `ScenePipelineProfile` (`AUTO`, `DESKTOP`, `MOBILE`, `END`), `IsValidScenePipelineProfile`, `IsMobileTargetPlatform`, and `ResolveScenePipelineProfile` to `engine/aurora/core/include/aurora/renderer/RendererTypes.h`, and add `pipelineProfile` to `RendererInitInfo` (default `AUTO`) and `RendererInfo` (default `DESKTOP`).
- [x] 1.3 Validate `pipelineProfile` in `RendererProvider::Create` and `FrameOrchestrator::Create`, forward `info.pipelineProfile` through `RendererRuntime.cpp` into `FrameOrchestratorInit`, resolve `baseInfo.pipelineProfile`, add `FrameFeaturePrepareContext::GetBackendCapabilities()` (overridden in `FeaturePrepareContextImpl`), and add `ScenePipelineProfile pipelineProfile = ScenePipelineProfile::DESKTOP;` to `SceneStageViewContext`.
- [x] 1.4 Add `AURORA_MOBILE_PROFILE` (`bool`, default `false`) to `engine/aurora/assets/shaders/aurora/config/pipeline_variants.json` and implement `AppendPipelineProfileVariants` in `GlobalVariantLayout.{h,cpp}`.

## 2. Shaders & Offline/Runtime Material Variant Integration

- [x] 2.1 Guard `#include <aurora/pipeline/SceneGiCommon.slang>`, `SampleSceneGi(...)`, and `gSceneGi` accesses with `#if !AURORA_MOBILE_PROFILE` in `Lit.slang`, `LitShading.slang`, `LitPbr.slang`, `Transparent.slang`, and `BuildingFacade.slang`.
- [x] 2.2 Add 4-tap IGN-rotated Vogel-disk PCF under `#if AURORA_MOBILE_PROFILE` in `ShadowSampling.slang` while preserving Desktop's 9-tap PCF unchanged.
- [x] 2.3 Extend `ScenePipelineRequests(const ShaderVariantSchema &, ScenePipelineProfile = ScenePipelineProfile::DESKTOP)` in `SceneRenderFeature.{h,cpp}`, forward `ResolveScenePipelineProfile(info.pipelineProfile)` from `SceneMaterialResolver.cpp`, forward platform-derived profile from `tools/asset_tool/ShaderUsageEmitter.cpp`, and add `AURORA_MOBILE_PROFILE: true` variants for `Lit.slang`, `LitPbr.slang`, `Transparent.slang`, and `BuildingFacade.slang` in `engine/aurora/resources.json`.

## 3. Desktop vs Mobile `SceneRenderPipeline` Budgets & Stage Updates

- [x] 3.1 Add `ScenePipelineBudgets` and `ResolveScenePipelineBudgets` to `SceneBlackboard.h`, add `pipelineProfile` and `budgets` fields to `SceneBlackboard` (forwarding `pipelineProfile` in `MakeStageViewContext`), add `profile = ScenePipelineProfile::AUTO` to `SceneRenderPipelineConfig`, and add the `RegisterScenePass(..., const SceneRenderPipelineConfig &)` overload in `SceneRenderFeature.{h,cpp}`.
- [x] 3.2 Add `ShadowCascadeLimits` to `SanitizeDirectionalShadowConfig` and `BuildDirectionalShadowCascades` (`SceneShadow.{h,cpp}`) and update `ShadowAndLightingStage::BuildLightingAndShadows` to apply `budgets.{maxShadowCascades, maxShadowResolution}` and allocate/clear/render/bind only the active cascade layers (`<= 2` on Mobile).
- [x] 3.3 Update `SceneBloomRenderer::{Prepare,Apply}` (`SceneBloomRenderer.{h,cpp}`) with `prepareAnamorphic` and `SceneBloomApplyOptions { maxMips, allowAnamorphic, format }`, update `PostProcessStage` (`PostProcessStage.{h,cpp}`) to respect `budgets.{enableGtao, enableSsr, maxBloomMips, enableAnamorphicBloom}` and `hdrFormat` for bloom & 1x1 fallback, and update `SceneTransparentRenderer::CopySceneColor` to preserve `R11G11B10_UFLOAT` on compact HDR targets.
- [x] 3.4 Update `SceneRenderPipeline::{Prepare,BuildView}` (`SceneRenderPipeline.cpp`) to validate and resolve the active profile, skip GI/VCT/GTAO/SSR/Hi-Z/DepthPrepass/anamorphic bloom on Mobile, omit `SAMPLED` on `sceneDepth` when no active mobile pass samples depth, emit `AURORA_MOBILE_PROFILE=1` in `PipelineValues()` on Mobile, and retain 100% Desktop parity.
- [x] 3.5 Add strict `--aurora-pipeline <auto|desktop|mobile>` CLI parsing in `AuroraModule::ProcessArgs` (`AuroraModule.cpp`) and forward the resolved profile into `RegisterScenePass`.

## 4. Blind TDD Verification & Static Audits

- [x] 4.1 Independent Test Author writes high-density blind CPU, shader-reflection (SPIR-V/DXIL/MSL), CLI/adaptor, and live GPU (Vulkan/DX12) tests covering every requirement and edge case, then physically isolates all blind test files before implementation.
- [x] 4.2 Independent Implementer implements sections 1–3 strictly from OpenSpec with zero visibility into blind tests.
- [x] 4.3 Restore blind tests, rebuild, and pass all blind tests, all affected CTest suites (each comfortably under 180s), and all live GPU suites (`Aurora.Pipeline.GpuTest`, `Aurora.Core.GpuTest`, `Aurora.Shader.GpuTest`, `Weather.NativeTest`, `Water.NativeTest`, `Terrain.NativeTest`, `Vegetation.NativeTest`, and `Aurora.Renderer.GpuSubmissionTest` excl. pre-existing `main` `EditorHostPickingTest`).
- [x] 4.4 Run `clang-format --dry-run -Werror`, ASCII/prohibited-pattern audit, `ShaderHeaders.Check`, `test_shader_headers.py`, `test_cmake_source_ownership.py`, and `openspec validate split-aurora-pc-mobile-pipeline`.
