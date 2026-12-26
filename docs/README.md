---
title: "SkyEngine Documentation"
description: "Index of SkyEngine technical documentation."
updated: "2026-12-24"
---

## SkyEngine Documentation

Technical documentation for engine contributors and technical users. All documents are written in English, in
Markdown, and grounded in the current repository state.

### Architecture

- [Multi-Platform Support](architecture/platform-support.md) - per-OS status of window/input/filesystem/process
  backends and RHI, with open TODOs and build caveats.
- [MCP Server Architecture Design](architecture/mcp-server-design.md) - engine MCP contracts (`engine/mcp`),
  in-process IPC host (`plugins/mcp`), editor providers, and native C++ `SkyMcpBridge` (`tools/sky_mcp`).
- [Module & Plugin Dependency Map](architecture/content-dependencies/README.md) - verified compile/link and runtime
  module-load dependency snapshot across engine subsystems and plugins (`dependencies.json` + `render.py`).

### Modules

- [Network Module](modules/network.md) - consolidated multiplayer engine subsystem (`engine/network/{core,adaptor}`):
  value-handle `ITransport`, factory `TransportRegistry`, built-in `LoopbackTransport` + weak-network simulator,
  multi-lane `NetworkHost`, replication v2, client prediction & lag compensation, World integration (`Network`,
  `Network.World`), and `SkyDedicatedServer` control/cluster planes.

### Plugins

- [Network Transport Plugin](plugins/network.md) - single `plugins/network` domain providing ENet UDP
  (`Network.Transport.Udp`) and optional Asio TCP/mTLS + RFC 6455 WebSocket (`Network.Transport.Stream`).
- [PVS Plugin](plugins/pvs.md) - precomputed visibility: render-independent core, runtime culling glue, streaming,
  visibility queries and serialization.

### Aurora

- [Aurora Shader Design & Legacy Migration](aurora/shader-design-and-migration.md) - Slang shader authoring,
  shared declarations, target artifacts, named parameter transactions, and legacy material migration.
- [Weather Sky Atmosphere Fog and Clouds on Aurora](aurora/environment-rendering-design.md) - Weather render
  features, shared optical transport, fog/cloud lighting, Aurora composition and resource requirements.

### Editor

- [Editor Framework Design](editor/editor-framework-design.md) - startup/project-manager flow and overall layout
  design for the sandbox (non-Qt) editor.
- [Editor UI Standards](editor/ui-standards.md) - single source of truth for `EditorActionRegistry`, `EditorWidgets`,
  `UiSkin`/`UiTheme`, icons, two-pass container layout, and dialog/viewer chrome.
- [Reflection Widget Framework](editor/reflection-widget-framework.md) - reflection-driven editor property UI.
- [Editor Preferences & Settings](editor/preferences-and-settings.md) - reflection-driven `PreferencesDialog`,
  dialog-owned `PreferencesSession`, and portable `PreferencesPersistence`.
- [Editor Asset Browser](editor/asset-browser.md) - virtual-path asset tree, cook status, asset mutation actions,
  and thumbnail seam in the Sandbox editor.
- [Material Editor View](editor/material-editor-design.md) - shader-schema-driven `.mat` / `.mati` editing via
  `MaterialEditorView` and `ReflectedFormView`.
- [Play-In-Editor (PIE)](editor/play-in-editor.md) - world duplication, the play session, and editor controls.
- [Editor UI Sizing & DPI Scaling](editor/ui-sizing-and-scaling.md) - single style source, content-derived sizing, DPI/UI scaling.
- [Editor Toolbar](editor/editor-toolbar.md) - quick-action toolbar (Open/Save/Undo/Redo), with a UE/JetBrains/VS Code/Unity comparison.

### Features

- [Asset Pipeline](features/asset-pipeline.md) - `assets.jsonl` identities, binary `SCAT v1` `catalog.bin`, `SPRD v3`
  split header/bulk products, handle-free `BulkIoService`, `CookEngine` + content-addressed `AssetDdc`, reflected
  `configs/cook_targets.jsonc`, and C++ `AssetTool` `SKYPGK2` packaging.
- [Layered Scene Authoring, Prefabs & OpenUSD Export](usd-scene-authoring.md) - zero-USD native layered `.world`
  authoring (`SceneStage` / `SceneLayer`, sublayers, prefabs, incremental sync) and optional OpenUSD export (`plugins/usd`).
- [Shader System](features/shader-system.md) - Aurora's Slang shader pipeline, module resource inventories,
  two-track shader caching (`ShaderLocalCache` DDC vs `PRODUCTS`), techniques, and named parameter transactions.
- [Audio Subsystem Boundaries](features/audio-subsystem.md) - engine `Audio` / `Audio.Metadata` / `Audio.World` layering
  and optional `plugins/audio` miniaudio device + offline decoder backend.
- [Navigation System Design](features/navigation-system-design.md) - Recast/Detour navmesh baking, v1/v2 persistence,
  pooled spatial queries, dynamic obstacles, modifier volumes, off-mesh links, DetourCrowd, terrain bridge, and editor workflow.
- [Weather System Design](features/weather-system-design.md) - `engine/weather` ownership, simulation, `.wpreset`
  presets & spatial volumes, World/Aurora/Editor integration, celestial authoring, and decoupled precipitation evaluation contract.
- [World Subsystems](features/world-subsystems.md) - the declarative world subsystem registry, `WorldDesc`,
  JSON persistence, and the editor world-config surface.
- [Soft-Body Technology and Architecture Comparison](features/softbody-technology-comparison.md) - simulation
  families, versioned solver/library evidence, mobile tradeoffs, and alternative coexistence architectures.
- [Multi-Provider Deformable Integration Plan](features/softbody-integration-plan.md) - scene-based selection,
  interaction domains, engine contracts, assets, Aurora presentation, mobile budgets, and delivery gates.
- [Game Project Build & Packaging](features/game-project-build.md) - creating a project, building its module,
  application identity/signing, platform IDE project generation, and the product-bundle packaging model.
- [Develop Builds](features/develop-build.md) - `Develop` CMake configuration policy (optimized with symbols and assertions).
- [Tests and Headless CI](features/testing-and-ci.md) - CPU vs `gpu`/`locale` CTest labels and headless CI workflow.
- [Cross-Platform Determinism](features/cross-platform-determinism.md) - constraints for bit-identical results
  across platforms: fixed-width integers, byte/char handling, endianness, floating point, ordering, and the
  `SKY_DETERMINISTIC_FP` build option.

### Adding documents

- One topic per file; group by `architecture/`, `modules/`, `plugins/`, `aurora/`, `editor/`, `features/`, or `guides/`.
- Start each file with YAML frontmatter (`title`, `description`, optional `module`, `updated`).
- Use `##` as the top-level heading inside the body (the title lives in the frontmatter).
- Add a link here whenever a document is added.
