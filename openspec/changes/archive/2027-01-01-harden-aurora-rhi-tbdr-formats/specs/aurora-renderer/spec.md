## ADDED Requirements

### Requirement: Fullscreen Full-Coverage LoadOp::DONT_CARE Authoring & Pipeline Adoption

`FrameGraphDeclarations::Fullscreen` (`IRenderFeature.h`) and `FrameGraphBuilder::Fullscreen` (`FrameGraphBuilder.cpp`) SHALL set `pass.fullCoverage = true` after `ValidateFullscreenPass(pass)` succeeds before submitting the pass to `Raster(...)`, while preserving all `ValidateFullscreenPass` rejections for non-fullscreen draws.

`FrameSubpassChain` SHALL additionally provide a `FrameSubpassChain(FrameGraphBuildContext &context, BackendCapabilities capabilitiesOverride) noexcept` overload (with the 1-argument constructor continuing to query `context.GetBackendCapabilities()`) so features applying per-feature tile-budget caps can lower subpass chains consistently with their chosen shader variants. `FrameSubpassChain::FlushCurrentSubpass()` SHALL set `pass.fullCoverage = true` whenever the emitted subpass is non-empty and every draw in the subpass was added via `FrameSubpassChain::Fullscreen(...)`. On the non-TBDR `Fetch + Append` ping-pong fallback path (where full-extent coverage is already validated), `FrameSubpassChain` SHALL emit `out.load = LoadOp::DONT_CARE` for the newly allocated ping-pong attachment whenever at least one direct draw in the subpass has `!blendEn`, full format channel `writeMask`, and `!depth.test` (retaining `LoadOp::CLEAR` otherwise).

Unconditional full-screen overwrite passes across Aurora and Weather render features SHALL emit `LoadOp::DONT_CARE` instead of `LoadOp::CLEAR` (leaving `LoadOp::LOAD` on blended/incremental passes and `LoadOp::CLEAR` on sparse multi-rect or inactive passes):
- `PostProcessStage` (`scene.tonemap`)
- `SceneBloomRenderer::RunFullscreen` (prefilter, downsample, upsample, anamorphic blur/combine, composite)
- `SceneEnvironmentRenderer` (`BuildLookup` active fullscreen path and `BuildSkyEnvironment` radiance/diffuse/specular passes)
- `SceneGiRenderer` (`scene.gi.trace`, `scene.gi.cache`, and MRT `scene.gi.integrate`)
- `SceneVctRenderer` (`scene.vct.relight` and `scene.vct.filter` full-extent passes; `scene.vct.voxelize` and sparse `scene.vct.pack` retain `LOAD`/`CLEAR`)
- `ScenePostProcessRenderer` (`scene.gtao`, `scene.gtao.composite`, `scene.ssr`)
- `SceneTransparentRenderer` (`scene.color.copy`)
- `SceneTsaaRenderer` (MRT `scene.tsaa.resolve`, `scene.tsaa.statistics`, `scene.tsaa.debug`, `scene.tsaa.sharpen`)
- `TextureToScreenFeature` (fullscreen blit)
- `EnvironmentRenderFeature` (MRT `weather.volume.integrate` via `Fullscreen`; blended `weather.transmittance`/`weather.scattering`/`weather.analytic`/`weather.tsaa.reactive` retain `LoadOp::LOAD`)
- `SceneHighlightRenderer` (`scene.highlight.outline` blends over `target.color` and SHALL retain `LoadOp::LOAD`)

#### Scenario: Fullscreen helpers, non-TBDR ping-pong fallback, and production fullscreen passes use LoadOp::DONT_CARE cleanly

- **WHEN** `FrameGraphBuilder::Fullscreen`, `FrameGraphDeclarations::Fullscreen`, non-TBDR `FrameSubpassChain` `Fetch+Append` ping-pong, and Aurora/Weather fullscreen render stages submit passes into a `FrozenFrameGraph` analyzed by `AnalyzeFrameGraph`
- **THEN** `Fullscreen` sets `fullCoverage = true` (still rejecting non-triangle draws), non-blended non-depth-tested non-TBDR ping-pong attachments use `LoadOp::DONT_CARE` + `fullCoverage = true`, unconditional fullscreen pipeline stages emit `LoadOp::DONT_CARE`, blended/sparse passes preserve `LoadOp::LOAD`/`LoadOp::CLEAR`, and `AnalyzeFrameGraph` succeeds with zero undefined-attachment errors
