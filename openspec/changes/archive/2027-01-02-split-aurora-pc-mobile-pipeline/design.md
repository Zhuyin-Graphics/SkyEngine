## Context

After hardening Aurora's TBDR formats (`R11G11B10_UFLOAT`, `LoadOp::DONT_CARE`, RenderPass2 negotiation) and HDR/exposure pipeline (Frame Pre-Exposure, FP16 HDR, Bloom-merged ToneMap with IGN dithering, cross-frame Sky IBL cache), Aurora still executes a single monolithic desktop feature set inside `SceneRenderPipeline`. Mobile targets (Android, iOS, HarmonyOS) need an explicit, first-class Mobile Forward PBR + lightweight post-process profile that runs shared game scenes without GI/VCT, GTAO, SSR, Hi-Z, Depth Prepass, 4-cascade 2048px shadows, or 8 B/px `RGBA16_SFLOAT` targets, while allowing desktop developers to preview and test the exact Mobile profile via `--aurora-pipeline mobile` or `SceneRenderPipelineConfig::profile = ScenePipelineProfile::MOBILE`.

## Goals / Non-Goals

**Goals:**
- Provide a single deterministic `ScenePipelineProfile` enum (`AUTO`, `DESKTOP`, `MOBILE`, `END`) and resolver shared across L0, L2, L3, L4, CLI, and offline shader cooking.
- Split `SceneRenderPipeline` execution budgets cleanly via pure value struct `ScenePipelineBudgets` without duplicating the 11-stage orchestrator or breaking any stage contributor (`Weather`, `Water`, `Terrain`, `Vegetation`, `Particle`, `UI`).
- Strip all GI/VCT Set 0 bindings and shader work from built-in PBR shaders on Mobile via `AURORA_MOBILE_PROFILE=1` while keeping Set 2 material layouts 100% identical across Desktop and Mobile.
- Cut Mobile VRAM and bandwidth via `R11G11B10_UFLOAT` HDR/Bloom/SceneCopy (with `RGBA16_SFLOAT` fallback), `<= 2`-layer `<= 1024` CSM shadow atlas, 4-tap mobile shadow PCF, `<= 4`-mip non-anamorphic bloom, and automatic memoryless depth eligibility when no active mobile pass samples depth.
- Keep Desktop execution 100% behaviorally identical to `origin/main` and keep per-platform shader compilation cost at 1x (never compiling both Desktop and Mobile variants redundantly at runtime).

**Non-Goals:**
- Implementing mobile-specific GI (lightmaps / SH light probes) or deferred mobile G-buffer pipelines in this change.
- Refactoring or renaming existing `engine/aurora/pipeline` directory structure.
- Modifying external feature internals (`Weather`, `Water`, `Terrain`, `Vegetation`, `Particle`) beyond exposing `pipelineProfile` on `SceneStageViewContext` for future adoption.

## Decisions

### 1. Platform-Driven `AUTO` Resolution (Not `supportsMemoryless`)
- **Decision**: `ResolveScenePipelineProfile(requested, isMobilePlatform)` maps `AUTO` to `MOBILE` strictly on mobile OS targets (`SKY_PLATFORM_ANDROID || SKY_PLATFORM_IOS || SKY_PLATFORM_OHOS`) and to `DESKTOP` on desktop OS targets (Windows, Linux, macOS).
- **Rationale**: Apple Silicon macOS desktops and CPU `MockRenderBackend` report `supportsMemoryless = true`. Desktop Apple Silicon hardware is a desktop workstation target that benefits from TBDR memoryless attachments and `tbdrSkipDepthPrepass` without downgrading rendering quality (dropping GI/GTAO/SSR/4-cascade shadows). Explicit `DESKTOP`/`MOBILE` overrides (via CLI `--aurora-pipeline`, `RendererInitInfo::pipelineProfile`, or `SceneRenderPipelineConfig::profile`) allow deterministic cross-profile testing on any machine (including running the Mobile profile on desktop RTX GPUs).

### 2. Profile Resolution Precedence & Fail-Closed Validation
- **Decision**:
  - `RendererProvider::Create` and `FrameOrchestrator::Create` reject `pipelineProfile >= ScenePipelineProfile::END` with `RendererErrorCode::INVALID_ARGUMENT`. `FrameOrchestrator::Create` resolves `init.pipelineProfile` via `ResolveScenePipelineProfile` and publishes the concrete `DESKTOP` or `MOBILE` value in `RendererInfo::pipelineProfile`.
  - `AuroraModule::ProcessArgs` parses `--aurora-pipeline <auto|desktop|mobile>` using the exact strict rules of `--aurora-transient-aliasing` (separate argument only, no `=`, no duplicates, no null/missing token, explicit `INVALID_ARGUMENT` on unknown values) and forwards `host.Get()->GetInfo().pipelineProfile` into `RegisterScenePass` via `SceneRenderPipelineConfig`.
  - `SceneRenderPipeline::Prepare` validates both `IsValidScenePipelineProfile(config.profile)` and `IsValidScenePipelineProfile(info.pipelineProfile)` fail-closed, then resolves:
    - `config.profile` if `config.profile == DESKTOP || config.profile == MOBILE`;
    - otherwise `ResolveScenePipelineProfile(info.pipelineProfile)`.
  - `RegisterScenePass` gains an overload taking `const SceneRenderPipelineConfig &config` that validates `id.IsValid()`, `IsValidScenePipelineProfile(config.profile)`, and `ValidateSceneEnvironmentQuality(config.environment)`.

### 3. Compact HDR Capability Flag in `BackendCapabilities`
- **Decision**: Add `bool supportsR11G11B10ColorTarget = false;` to `BackendCapabilities`.
- **Rationale**: `SceneRenderPipeline::BuildView` only has `FrameGraphServices::GetBackendCapabilities()` (not `Device::GetFormatFeatureFlags`). Probing `PixelFormat::R11G11B10_UFLOAT` once in `RhiRenderBackendBase::InitBase` for `(COLOR | BLEND | SAMPLE | SAMPLE_FILTER)` guarantees that `R11G11B10_UFLOAT` is selected on Mobile only when all HDR render-target, blending (decals, transparent, sky, water), and linear-filtered sampling (bloom, tonemap, refraction copy) requirements are hardware-supported, falling back seamlessly to `PixelFormat::RGBA16_SFLOAT` otherwise. `MockRenderBackendConfig` sets `supportsR11G11B10ColorTarget = true` by default (matching `MockRenderBackend::GetFormatFeatureFlags`).
- **FrameFeaturePrepareContext**: Add `virtual BackendCapabilities GetBackendCapabilities() const noexcept { return {}; }` (overridden in `FeaturePrepareContextImpl` to return `backend.GetCapabilities()`) for symmetry with `FrameGraphServices` without breaking any existing mock contexts.

### 4. `AURORA_MOBILE_PROFILE` Variant & 1x Runtime Compilation
- **Decision**:
  - Register `{"key": "AURORA_MOBILE_PROFILE", "type": "bool", "default": false}` in `engine/aurora/assets/shaders/aurora/config/pipeline_variants.json` (3 total bits inside `reservedBits = 16`).
  - Add `AppendPipelineProfileVariants(ScenePipelineProfile profile, const GlobalVariantLayout &layout, ShaderVariant &pipelineValues)` in `GlobalVariantLayout.{h,cpp}`: when `AURORA_MOBILE_PROFILE` is declared in `layout`, sets `{AURORA_MOBILE_PROFILE, 1, BOOL}` for `MOBILE` and removes/omits it for `DESKTOP` (canonical default = empty `ShaderVariant`). If `layout` does not declare `AURORA_MOBILE_PROFILE` (e.g. minimal unit-test virtual JSON), it is a no-op so existing tests never fail schema validation.
  - Extend `ScenePipelineRequests(const ShaderVariantSchema &schema, ScenePipelineProfile profile = ScenePipelineProfile::DESKTOP)` to return `{ShaderVariant{{{Name("AURORA_MOBILE_PROFILE"), 1u, entry->type}}}}` when resolved `profile == MOBILE` and `AURORA_MOBILE_PROFILE` is a `PIPELINE` entry in `schema`, and `{ShaderVariant{}}` otherwise.
  - `SceneMaterialResolver` passes `ResolveScenePipelineProfile(info.pipelineProfile)` to `ScenePipelineRequests`, so runtime compilation builds strictly 1 pipeline variant per material for the active profile (no 2x shader compile penalty).
  - `AssetTool` `ShaderUsageEmitter` passes `MOBILE` for `ANDROID`/`IOS`/`HARMONYOS` and `DESKTOP` for desktop platforms, and `engine/aurora/resources.json` adds explicit `"AURORA_MOBILE_PROFILE": true` variants for `Lit.slang`, `LitPbr.slang`, `Transparent.slang`, and `BuildingFacade.slang` so packaged `PRODUCTS` distributions include pre-cooked mobile shaders.
- **Shader Stripping**:
  - `Lit.slang`, `LitShading.slang`, `LitPbr.slang`, `Transparent.slang`, and `BuildingFacade.slang` guard `#include <aurora/pipeline/SceneGiCommon.slang>`, `SampleSceneGi(...)`, and `gSceneGi.controls.w` with `#if !AURORA_MOBILE_PROFILE`. This removes all 5 GI Set 0 bindings (`gSceneGi`, `gGiIrradiance`, `gGiDistance`, `gGiVctVolume`, `gGiSampler`) on Mobile, lowering Set 0 sampled images from 9 to 6 while keeping Set 2 (`MaterialSet2Layout`) identical.
  - `ShadowSampling.slang` uses 4-tap IGN-rotated Vogel-disk PCF (`16` bilinear taps/px) under `#if AURORA_MOBILE_PROFILE` and retains 9-tap PCF (`36` bilinear taps/px) on Desktop.

### 5. Mobile Budgets, Shared Scene Gracefulness & TBDR Depth Eligibility
- **Decision**: Define `ScenePipelineBudgets` and `ResolveScenePipelineBudgets(requestedProfile, caps, requestedDepthPrepass = false, isMobilePlatform = IsMobileTargetPlatform())` in `SceneBlackboard.h`:
  | Budget Field | `DESKTOP` | `MOBILE` |
  |---|---|---|
  | `enableDepthPrepass` | `requestedDepthPrepass && !caps.supportsMemoryless` | `false` |
  | `enableGi` | `true` | `false` |
  | `enableGtao` | `true` | `false` |
  | `enableSsr` | `true` | `false` |
  | `enableAnamorphicBloom` | `true` | `false` |
  | `mobileShaderProfile` | `false` | `true` |
  | `maxShadowCascades` | `4` | `2` |
  | `maxShadowResolution` | `4096` | `1024` |
  | `maxBloomMips` | `5` | `4` |
  | `hdrFormat` | `RGBA16_SFLOAT` | `caps.supportsR11G11B10ColorTarget ? R11G11B10_UFLOAT : RGBA16_SFLOAT` |
- **Shared Scene Compatibility**: Payload validation (`Validate(...)`) stays strict on both profiles (bad numbers or mismatched flags still fail closed), while `Prepare` and `BuildView` gracefully bypass disabled desktop stages (`GI`, `GTAO`, `SSR`, `Hi-Z`, `DepthPrepass`, anamorphic bloom) and clamp CSM/Bloom budgets on Mobile so a single authored World runs seamlessly on both PC and Mobile.
- **Shadow Atlas Layer Reduction**: `SanitizeDirectionalShadowConfig` and `BuildDirectionalShadowCascades` accept optional `ShadowCascadeLimits { maxCascades = 4, maxResolution = 4096 }`. `ShadowAndLightingStage::BuildLightingAndShadows` allocates `desc.arrayLayers = shadowPlan ? shadowPlan->cascadeCount : std::clamp(budgets.maxShadowCascades, 1u, 4u)` and clears/renders/binds strictly `[0, desc.arrayLayers)`. `ShadowSampling.slang` already clamps cascade indices to `cascadeCount`, so `<= 2` layers on Mobile cuts shadow atlas VRAM up to 8x (2×1024² vs 4×2048²).
- **Bloom & SceneCopy Compact HDR**:
  - `SceneBloomRenderer::Prepare(context, shaders, bool prepareAnamorphic = true)` skips compiling `FSAnamorphicBlur` and `FSAnamorphicCombine` when `prepareAnamorphic == false`.
  - `SceneBloomRenderer::Apply(..., const SceneBloomApplyOptions &options = {})` clamps mip levels to `std::clamp(options.maxMips, 1u, 5u)`, skips anamorphic passes when `!options.allowAnamorphic`, and allocates bloom RTs in `options.format` (`bb.hdrFormat`).
  - `PostProcessStage::ToneMap` allocates the 1×1 black fallback bloom image in `blackboard.hdrFormat`.
  - `SceneTransparentRenderer::CopySceneColor` allocates `sceneColorCopy` in `R11G11B10_UFLOAT` when `sourceFormat == R11G11B10_UFLOAT` (else `RGBA16_SFLOAT`).
- **Memoryless Depth Eligibility**: In `SceneRenderPipeline::BuildView`, `gtaoActive = bb.budgets.enableGtao && bb.postSettings.gtao.enabled` and `ssrActive = bb.budgets.enableSsr && bb.postSettings.ssr.enabled` replace raw `postSettings.{gtao,ssr}.enabled` when computing `needDepth`, `needSampledDepth`, and SSR `EnsureStableDepth`. When a Mobile view has no decals/TSAA/refractive-depth/depth-sampling extensions, `sceneDepth` omits `ImageUsageFlagBit::SAMPLED` and `RenderPassPlanner` automatically elides dead depth stores and promotes `sceneDepth` to memoryless on `supportsMemoryless` GPUs.

## Risks / Trade-offs

- **Custom third-party shader ignoring `AURORA_MOBILE_PROFILE`**: If a user-authored shader still declares `gSceneGi` while running on Mobile (`!budgets.enableGi`), `PassResourceBindings::ApplySets` fails explicitly with an unbound-resource `FrameError` (fail-closed) rather than silently reading uninitialized textures. Built-in shaders strip `gSceneGi` completely.
- **Shadow atlas layers on Desktop**: When a Desktop view has a directional light with default `shadowCascadeCount = 4` (or no directional shadow light), `atlasLayers == 4`, preserving 100% compatibility with existing Desktop tests; when a light explicitly requests fewer cascades (e.g. 2), only those layers are allocated and cleared.
- **CI Test Runtime**: Because `SceneMaterialResolver` compiles strictly 1 profile variant per material and `Aurora.PipelineTest` shards cross-target Slang tests across 6 shards, new blind tests must keep Slang compilation fast and shard-friendly so every CTest entry stays well under 180s.
