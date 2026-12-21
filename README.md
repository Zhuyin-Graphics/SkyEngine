# SkyEngine

[![Build Windows](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-windows.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-windows.yml)
[![Build macOS-x86](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-x86.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-x86.yml)
[![Build macOS-arm](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-arm.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-arm.yml)
[![Build Linux](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-linux.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-linux.yml)
[![Build Android](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-android.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-android.yml)
[![Build iOS](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-ios.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-ios.yml)
[![Build contracts](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-contracts.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-contracts.yml)

SkyEngine is a modular C++20 game engine with a layered runtime, Aurora renderer, engine-drawn Sandbox editor, plugin system, and Python-based build helpers. The repository targets desktop and mobile platforms and uses CMake as the primary build system.

## Showcase

![SkyEngine Sandbox Editor](docs/images/editor-scene-physics.png)

*Sandbox Editor (engine-drawn UI on Aurora Vulkan): scene outliner, 3D viewport with physical atmosphere and shadows, selection highlight, asset browser, and reflection-driven component inspector.*

## Overview

- Language and standard: C++20
- Build system: CMake
- Primary output location: `output/bin` for non-Android builds
- Supported third-party bootstrap platforms: `Win32`, `MacOS-x86`, `MacOS-arm`, `IOS`, `Android`, `HarmonyOS`, `Linux`

The codebase is organized around layered engine foundations, domain subsystems, and optional plugins:

| Area | Path | Purpose |
| --- | --- | --- |
| Core runtime | `engine/core` | Math, curves, sparse `VdbTree` volumes, `VirtualMemory`/allocators, file system, logging, async utilities |
| Application framework | `engine/framework` | Windowing, input, asset pipeline (`assets.jsonl` / `SPRD v2` / `SPDI v1` / `AssetRef` / `AssetClosure`), reflection visitor, `WorldSignal`, `WorldStreaming` |
| Rendering (foundation) | `engine/aurora` | Aurora RHI (`Vulkan` / `DX12` / `Metal`), FrameGraph renderer (CSM, clustered lighting, GTAO/SSR, GPU-driven culling/Hi-Z), Slang shader compiler, cook, editor |
| Content (foundation) | `engine/content` | Native layered `.world` scenes (`SceneStage` / prefabs), curve assets, builder, editor documents & views |
| Animation | `engine/animation` | Skeleton/clip/graph core (`Animation` + optional ACL), assets, World adaptor (notify states & dynamic sockets), builder, editor |
| Audio | `engine/audio` | Backend-neutral audio core, assets/metadata, World playback adaptor (`AudioCueBankComponent`) |
| Particle | `engine/particle` | 5-stage CPU/GPU particle core, assets, World (`ParticleCueComponent`) & Aurora render adaptors, builder, editor |
| Weather | `engine/weather` | Homogeneous & spatial-volume weather simulation, `.wpreset` assets, builder, World & Aurora sky/atmosphere/fog/cloud integration, editor |
| UI (foundation) | `engine/ui` | Render-independent UI layout/widgets (`UI.Interface`, `UI`), optional FreeType font provider (`UI.FreeType`), headless document editor (`UI.Editor`) |
| Network | `engine/network` | Backend-swappable multiplayer subsystem (`engine/network/{core,adaptor}`: `ITransport`, `TransportRegistry`, `LoopbackTransport`, `NetworkHost`, replication, prediction, lag compensation) |
| Script & MCP contracts | `engine/script`, `engine/mcp` | Language-neutral script abstraction & reflection bridge; MCP tool/resource contracts & schema builder |
| Feature interfaces | `engine/{physics,navigation,terrain,vegetation}` | Consumer-owned interfaces & shared types implemented by plugins |
| Editor | `engine/sandbox` | Sandbox editor (`EditorCore`, `EditorUi`, `EditorWidgets`, `EditorShell`, `EditorRender`, `SandboxModule`, `SandboxEditor`) |
| Launcher templates | `engine/templates` | Project-owned runtime launcher templates (generated under `<Project>/native`) |
| Plugins | `plugins` | Optional modules: `jolt`, `recast`, `softbody`, `terrain`, `vegetation`, `pvs`, `audio`, `console`, `network` (ENet UDP + optional Asio stream), `python`, `usd` (export-only), `mcp` |
| Tools | `tools` | `AssetTool` (headless batch cook/audit/export), `SkyMcpBridge` (native C++ MCP bridge), `SkyDedicatedServer` (control plane & cluster node) |
| Engine assets | `assets` | Materials, textures, fonts, shapes, splash resources (Aurora Slang shaders live under `engine/aurora/assets/shaders/`) |
| Python tooling | `python` | Third-party bootstrap, prebuilt fetcher, project packaging, shader header export, and test helpers |

## CI Status

GitHub Actions workflows run on pushes and pull requests to `main`, and can also be triggered manually via `workflow_dispatch`. Platform jobs consume prebuilt third-party SDK archives pinned in `cmake/thirdparty_prebuilt.json` (`python/third_party_fetch.py` from `Zhuyin-Graphics/SkyEngine-3RD`).

| Platform / Check | Workflow | Runner & Toolchain | Scope | Status |
| --- | --- | --- | --- | --- |
| Windows (`Win32`, x86_64) | `build-windows.yml` | `windows-2022`, MSVC 2022 + Ninja Multi-Config + `sccache`, Debug | Full build (`SandboxEditor` + tests; USD/Python/Tracy off) + headless CTest (`-LE '^(gpu\|locale)$'`) | [![Build Windows](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-windows.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-windows.yml) |
| macOS Intel (`MacOS-x86`, x86_64) | `build-macos-x86.yml` | `macos-15-intel`, Apple Clang + Ninja Multi-Config + `sccache`, Debug | Full build (`SandboxEditor` + tests; USD/Python/Tracy off) + headless CTest (`-LE '^(gpu\|locale)$'`) | [![Build macOS-x86](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-x86.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-x86.yml) |
| macOS Apple Silicon (`MacOS-arm`, arm64) | `build-macos-arm.yml` | `macos-15`, Apple Clang + Ninja Multi-Config + `sccache`, Debug | Full build (`SandboxEditor` + tests; USD/Python/Tracy off) + headless CTest (`-LE '^(gpu\|locale)$'`) | [![Build macOS-arm](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-arm.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-macos-arm.yml) |
| Linux (`Linux`, x86_64) | `build-linux.yml` | `ubuntu-24.04`, GCC + Ninja + `sccache`, Debug | Full build (`SandboxEditor` + tests; USD/Python/Tracy off) + headless CTest (`-LE '^(gpu\|locale)$'`) | [![Build Linux](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-linux.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-linux.yml) |
| Android (`Android`, arm64-v8a) | `build-android.yml` | `ubuntu-latest`, Gradle Prefab + NDK r28 + `sccache` (API 31), Debug | Runtime APK compile & `.so` inventory check (`SKY_BUILD_SANDBOX=OFF`, `SKY_BUILD_TOOL=OFF`, `SKY_BUILD_TEST=OFF`) | [![Build Android](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-android.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-android.yml) |
| iOS (`IOS`, OS64 arm64) | `build-ios.yml` | `macos-15`, Xcode + `ios-cmake` (iOS 13.0+), Debug | Unsigned runtime cross-compile (`SKY_BUILD_SANDBOX=OFF`, `SKY_BUILD_TOOL=OFF`, `SKY_BUILD_TEST=OFF`, `CODE_SIGNING_ALLOWED=NO`) | [![Build iOS](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-ios.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-ios.yml) |
| Build contracts (`source-ownership`) | `build-contracts.yml` | `windows-latest`, Python 3 | CMake source-ownership contract tests without third-party SDKs | [![Build contracts](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-contracts.yml/badge.svg)](https://github.com/Zhuyin-Graphics/SkyEngine/actions/workflows/build-contracts.yml) |
| HarmonyOS (`HarmonyOS`, arm64-v8a) | — | — | Local build via Huawei OHOS Native SDK (API 26) | Not in CI |

## Repository Layout

```text
SkyEngine/
├── assets/          # Materials, textures, fonts, shapes, splash resources
├── cmake/           # Shared CMake configuration and helpers
├── configs/         # Runtime module manifests and cook presets
├── docs/            # Technical documentation (English Markdown)
├── engine/          # Engine foundations, domain subsystems, interfaces, sandbox editor, launcher templates
├── openspec/        # 20 canonical domain specs, active change proposals, and archives
├── plugins/         # Optional engine plugins controlled by plugins/plugins.json
├── python/          # Third-party bootstrap, packaging, and shader/test utilities
└── tools/           # AssetTool, SkyMcpBridge, and SkyDedicatedServer
```

## Prerequisites

### Required

- CMake 3.19 or newer
- Python 3
- Git
- A platform toolchain supported by CMake

### Python dependencies

Install the repository Python dependencies before using the helper scripts:

```bash
python3 -m pip install -r python/requirements.txt
```

### Editor build

The editor is the **sandbox editor** (`SandboxEditor` + `SandboxModule`), built with `-DSKY_BUILD_SANDBOX=ON`. It
uses the engine's own UI stack, not Qt.

## Build Workflow

SkyEngine uses a two-stage build flow:

1. Bootstrap third-party packages with `python/third_party.py`
2. Configure and build the engine with CMake

If the third-party stage is skipped, CMake will not be able to resolve required dependencies.

### 1. Build third-party dependencies

Canonical command:

```bash
python3 python/third_party.py -p <platform> -o <thirdparty_root> -j <jobs>
```

Supported platform values:

| Platform | Notes |
| --- | --- |
| `Win32` | Windows x86_64 |
| `MacOS-x86` | macOS Intel |
| `MacOS-arm` | macOS Apple Silicon |
| `IOS` | iOS arm64 |
| `Android` | Android arm64-v8a |
| `Linux` | Linux desktop |

Useful options:

| Option | Description |
| --- | --- |
| `-i`, `--intermediate` | Download/build workspace, defaults to `<output>/intermediate` |
| `-o`, `--output` | Required third-party output root, preferably outside the engine checkout |
| `-e`, `--engine` | Engine root, defaults to the current repository root |
| `-p`, `--platform` | Target platform |
| `-j`, `--jobs` | Parallel build jobs, `0` means auto |
| `-t`, `--target` | Build a single package |
| `-l`, `--list` | List known packages |
| `-f`, `--force` | Force rebuild even when cached metadata says up to date |
| `-c`, `--clean` | Clean package work trees |

Shared output layout (only built platforms are present):

```text
sky_3rd/
├── intermediate/                    # Source checkouts and regenerable build trees
├── thirdparty_cache_Win32.cmake     # Generated cache for each built platform
├── Win32/
├── MacOS-x86/
├── MacOS-arm/
├── IOS/
├── Android/
└── Linux/
```

`3RD_PATH` points to a platform subdirectory, such as `<thirdparty_root>/Win32`; `-o` points to its parent. Multiple engine checkouts can consume the same installed packages when their dependency versions, build options and toolchains are compatible. Use a separate output root for incompatible versions, and do not run concurrent third-party builds into the same root. Metadata checks compare package declarations; they do not verify toolchain compatibility or file integrity.

Examples:

```bash
# Build all third-party packages for Apple Silicon macOS
python3 python/third_party.py -p MacOS-arm -o ../sky_3rd -j 8

# Build all third-party packages for Windows
python3 python/third_party.py -p Win32 -o <thirdparty_root> -j 8

# Build one package into a custom output root
python3 python/third_party.py -p Linux -o <thirdparty_root> -t sfmt

# Check a shared Windows installation against this checkout's dependency list
python3 python/third_party.py -p Win32 -o <thirdparty_root> --check --strict

# Or fetch a pinned prebuilt Debug SDK archive (Win32 / MacOS-x86 / MacOS-arm / Linux / Android / IOS)
python3 python/third_party_fetch.py -p Linux -o ../sky_3rd --config Debug
```

### 2. Configure CMake

General configure shape:

```bash
cmake -S . -B <build_dir> \
  -G <generator> \
  -D3RD_PATH=<thirdparty_root>/<platform>
```

For an external shared root, pass `-D3RD_PATH=<thirdparty_root>/<platform>` explicitly or put that cache variable in an ignored `CMakeUserPresets.json` preset. Existing build trees remember it. Legacy in-repository `build_3rd/thirdparty_cache_<platform>.cmake` (or `thirdparty_cache.cmake`) is still auto-loaded when `3RD_PATH` is empty.

Common CMake switches:

| Option | Description |
| --- | --- |
| `-DSKY_BUILD_SANDBOX=ON` | Build the sandbox editor and its shell/module |
| `-DSKY_BUILD_TEST=ON` | Enable test targets and `ctest` |
| `-DSKY_BUILD_TOOL=ON` | Build developer tool facilities (implies `SKY_DEVELOP=ON`) |
| `-DSKY_BUILD_JOLT=ON/OFF` | Toggle Jolt physics plugin (`plugins/jolt`) |
| `-DSKY_BUILD_RECAST=ON/OFF` | Toggle Recast navigation plugin (`plugins/recast`) |
| `-DSKY_BUILD_SOFTBODY=ON/OFF` | Toggle SoftBody plugin (`plugins/softbody`) |
| `-DSKY_BUILD_TERRAIN=ON/OFF` | Toggle Terrain plugin (`plugins/terrain`) |
| `-DSKY_BUILD_VEGETATION=ON/OFF` | Toggle Vegetation plugin (`plugins/vegetation`) |
| `-DSKY_BUILD_PVS=ON/OFF` | Toggle PVS plugin (`plugins/pvs`) |
| `-DSKY_BUILD_AUDIO=ON/OFF` | Toggle miniaudio device/decoder plugin (`plugins/audio`) |
| `-DSKY_BUILD_CONSOLE=ON/OFF` | Toggle Console plugin (`plugins/console`) |
| `-DSKY_BUILD_NETWORK=ON/OFF` | Toggle Network World integration and `SkyDedicatedServer` (`cmake/options.cmake`) |
| `-DSKY_BUILD_NETWORK_PLUGIN=ON/OFF` | Toggle consolidated `plugins/network` transport plugin |
| `-DSKY_BUILD_NETWORK_STREAM=ON/OFF` | Toggle optional Asio TCP/mTLS + WebSocket transport and HTTP control plane (`cmake/options.cmake`) |
| `-DSKY_BUILD_PYTHON=ON/OFF` | Toggle Python scripting plugin (`plugins/python`, default `OFF`) |
| `-DSKY_BUILD_USD=ON/OFF` | Toggle OpenUSD export-only plugin (`plugins/usd`, default `OFF`, requires Editor + Develop) |
| `-DSKY_BUILD_MCP=ON/OFF` | Toggle MCP local IPC server & editor plugin (`plugins/mcp`, default `OFF`, requires Develop) |
| `-DSKY_BUILD_COMPRESSION=ON/OFF` | Toggle Framework built-in LZ4 support (`cmake/options.cmake`) |
| `-DSKY_BUILD_FREETYPE=ON/OFF` | Toggle the FreeType UI font provider (`cmake/options.cmake`) |
| `-DSKY_USE_TRACY=ON` | Enable Tracy profiling hooks |
| `-DSKY_MATH_SIMD=ON` | Enable SIMD math optimizations |

Platform examples:

```bash
# macOS Apple Silicon
cmake -S . -B build-macos-arm \
  -G Xcode \
  -D3RD_PATH=$PWD/../sky_3rd/MacOS-arm \
  -DSKY_BUILD_SANDBOX=ON
```

```cmd
:: Windows
cmake -S . -B build-win32 ^
  -G "Visual Studio 17 2022" ^
  -D3RD_PATH=<thirdparty_root>/Win32 ^
  -DSKY_BUILD_SANDBOX=ON
```

```bash
# Linux (requires ninja-build, libx11-dev, libxcb1-dev)
cmake -S . -B build-linux \
  -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -D3RD_PATH=$PWD/../sky_3rd/Linux \
  -DSKY_BUILD_SANDBOX=ON \
  -DSKY_BUILD_TEST=ON

# iOS (OS64 arm64, unsigned cross-compile)
cmake -S . -B build-ios \
  -G Xcode \
  -DCMAKE_TOOLCHAIN_FILE=$PWD/../sky_3rd/intermediate/ios-cmake/ios.toolchain.cmake \
  -DPLATFORM=OS64 \
  -DDEPLOYMENT_TARGET=13.0 \
  -D3RD_PATH=$PWD/../sky_3rd/IOS \
  -DSKY_BUILD_SANDBOX=OFF \
  -DSKY_BUILD_TOOL=OFF \
  -DSKY_BUILD_TEST=OFF
```

### 3. Build targets

Build the generated project:

```bash
cmake --build <build_dir> --config Release --parallel
```

For non-Android builds, executables and shared libraries are emitted under `output/bin` or `output/bin/<Config>` depending on the generator.

### 4. Run tests

Tests are only available when configured with `-DSKY_BUILD_TEST=ON`.

```bash
ctest --test-dir <build_dir> -C Release --output-on-failure
```

## Plugin Configuration

Compile-time plugin selection is driven by `plugins/plugins.json`. Each entry defines the plugin directory, the controlling CMake variable, and whether the plugin requires editor mode.

Engine subsystems (`engine/animation`, `engine/particle`, `engine/weather`, `engine/network`) are controlled in `cmake/options.cmake` (`SKY_BUILD_ANIMATION=ON`, `SKY_BUILD_PARTICLE=ON`, `SKY_BUILD_WEATHER=ON`, `SKY_BUILD_NETWORK=ON`, `SKY_BUILD_NETWORK_STREAM=OFF`), with pure CPU core libraries remaining available even when World/editor integration is disabled. They do not require plugin manifest entries.

Current plugin defaults (all 12 entries in `plugins/plugins.json`):

- `SKY_BUILD_JOLT=ON`
- `SKY_BUILD_RECAST=ON`
- `SKY_BUILD_SOFTBODY=ON`
- `SKY_BUILD_TERRAIN=ON`
- `SKY_BUILD_VEGETATION=ON`
- `SKY_BUILD_PVS=ON`
- `SKY_BUILD_AUDIO=ON`
- `SKY_BUILD_CONSOLE=ON`
- `SKY_BUILD_NETWORK_PLUGIN=ON`
- `SKY_BUILD_PYTHON=OFF`
- `SKY_BUILD_USD=OFF` (`requires_editor: true`, export-only)
- `SKY_BUILD_MCP=OFF` (requires `SKY_DEVELOP=ON`)

This compile-time selection is separate from runtime module loading.

Framework also provides built-in LZ4 compression by default (`SKY_BUILD_COMPRESSION=ON` in `cmake/options.cmake`); it does not require a runtime module.

- `configs/modules_game.json` controls modules loaded by the game/runtime launcher
- `configs/modules_editor.json` controls modules loaded by the editor configuration

Keep both in sync when introducing a newly enabled plugin into a real runtime workflow.

## Main Targets

The top-level build commonly produces the following targets:

| Target | Purpose |
| --- | --- |
| `SandboxEditor` | Sandbox editor executable (engine-drawn UI, non-Qt) |
| `SandboxModule` | Editor shell/module loaded at runtime by `SandboxEditor`; rebuild it when changing editor UI code |
| `Aurora.Render` | Aurora render module |
| `Aurora.Vulkan` / `Aurora.DX12` / `Aurora.Metal` | Aurora RHI backends (selected by platform/runtime) |
| `Aurora.ShaderCompiler` | Aurora Slang shader compiler module |
| `Aurora.Cook` | Aurora offline asset cook module |
| `AssetTool` | Stateless command-line asset cooking, scene export, and product audit tool (`tools/asset_tool`) |
| `SkyMcpBridge` | Native C++ MCP `stdio` bridge (`tools/sky_mcp`, built when `SKY_BUILD_MCP=ON`) |
| `SkyDedicatedServer` | Dedicated multiplayer server executable (`tools/dedicated_server`) |

The runtime host is project-owned (generated under `<Project>/native`); the engine no longer ships a runtime launcher executable.

## Running

### Game Runtime

The engine no longer ships its own runtime launcher; the runtime host is **project-owned**. Create a project and
build its launcher (see `docs/features/game-project-build.md`):

```bash
python3 python/package_project.py create --dir <parent> --name MyGame
python3 python/package_project.py generate --project <parent>/MyGame --preset MyGame-macos
cmake --build --preset macos   # in <Project>/native -> <Project>/build/<platform>/bin/<Name>
```

The editor is a separate host built as `SandboxEditor`.

### Editor

When built with `SKY_BUILD_SANDBOX=ON`:

```bash
./output/bin/<Config>/SandboxEditor
```

## Assets And Shaders

- **Aurora Slang shaders**: live under `engine/aurora/assets/shaders/` (built-in materials `aurora/materials/{Unlit,Lit,LitPbr,Transparent,Water,BuildingFacade,Shadow,Motion}.slang`, pipeline passes, and exported `.slangh` headers managed by `engine/aurora/resources.json` and staged by `ShaderResources.Stage`).
- **Engine-side assets (`assets/`)**: material definitions (`assets/materials`), textures (`assets/textures`), fonts (`assets/fonts`), shapes (`assets/shapes`), and splash resources (`assets/splash`).

Shader compilation is provided by the Aurora Slang-based shader compiler (`Aurora.ShaderCompiler.Static` and the `Aurora.ShaderCompiler` module) with a two-track cache (`ShaderLocalCache` dev DDC vs shipping `PRODUCTS`; see `docs/features/shader-system.md`).

## Notes

- The editor is the sandbox editor (`-DSKY_BUILD_SANDBOX=ON`)
- The runtime launcher is project-owned (generated under `<Project>/native` + `<Project>/build/<platform>`); the engine ships launcher **templates** under `engine/templates/launcher/`
- Desktop builds also configure `tools/` (`AssetTool`, `SkyDedicatedServer`, and `SkyMcpBridge` when `SKY_BUILD_MCP=ON`)
