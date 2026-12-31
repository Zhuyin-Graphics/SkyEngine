---
name: skyengine-project-reference
description: Reference the SkyEngine project layout, build targets, module dependencies, and third-party library map when answering architecture or repository structure questions.
metadata:
  source: README.md, CMakeLists.txt, plugins/plugins.json, cmake/options.cmake, cmake/thirdparty.json
  audience: contributors
---

# SkyEngine Project Reference

Use this skill when the task needs repository context instead of fresh exploration, especially for:

- explaining where a subsystem lives
- mapping target names to source directories
- recalling build flags and plugin toggles
- identifying third-party dependencies and their purpose
- summarizing render backends, asset pipeline, or module relationships

## Working rules

- Treat this skill as a quick-reference source for repository structure and build knowledge.
- Prefer this reference before doing broad repo searches when the user asks for high-level project understanding.
- If the request depends on current file contents beyond this document, verify with tools instead of assuming.
- Quote paths, targets, and flags exactly as listed here.

## SkyEngine 项目速查手册

## 概览

SkyEngine 是模块化游戏引擎，C++20，支持 Windows / macOS (`MacOS-x86`, `MacOS-arm`) / Linux / Android / iOS / HarmonyOS。
构建系统：CMake 3.19+，非 Android/OHOS 默认输出目录 `output/bin/`（多配置生成器下为 `output/bin/<Config>/`）。

---

## 目录结构

```text
SkyEngine/
├── engine/                 # 引擎基础层、领域子系统、特性接口、Sandbox 编辑器与启动模板
│   ├── core/               # 基础库（数学/曲线/稀疏 VdbTree/VirtualMemory 与分配器/文件/日志/异步）
│   ├── framework/          # 应用框架（窗口/输入/资产管线/ReflectionVisitor/WorldSignal/WorldStreaming/模块管理/内置 LZ4 压缩）
│   ├── aurora/             # Aurora foundation 渲染层（RHI/Core/Shader/Pipeline/Adaptor/Runtime/Cook/Editor）
│   ├── content/            # Content foundation 内容层（原生分层 .world 场景/Curve/Builder/Editor）
│   ├── animation/          # 完整动画子系统（core/assets/adaptor/builder/editor）
│   ├── audio/              # 音频引擎子系统（core/assets/adaptor；设备后端在 plugins/audio）
│   ├── particle/           # 完整粒子子系统（5-stage CPU/GPU core/assets/adaptor/builder/editor）
│   ├── weather/            # 完整天气子系统（core/assets/builder/adaptor/render/editor）
│   ├── ui/                 # UI foundation（UI.Interface/core/freetype/editor）
│   ├── network/            # 可切换后端的多人网络子系统（core/adaptor；传输插件在 plugins/network）
│   ├── script/             # 语言无关脚本抽象与 World 集成（core/world）
│   ├── mcp/                # MCP 工具与资源契约、Schema 生成与跨 DLL 注册表
│   ├── physics/            # 物理接口与软体接口（实现在 plugins/jolt、plugins/softbody）
│   ├── navigation/         # 导航接口（实现在 plugins/recast）
│   ├── terrain/            # 地形接口（实现在 plugins/terrain）
│   ├── vegetation/         # 植被接口（实现在 plugins/vegetation）
│   ├── sandbox/            # 非 Qt 引擎自绘 Sandbox 编辑器（core/ui/widgets/shell/render/module/app）
│   └── templates/          # 项目级原生 Launcher 模板（引擎本身不再内置 Launcher 可执行目标）
├── plugins/                # 可选插件（由 plugins/plugins.json 控制编译开关）
├── tools/                  # 独立工具（asset_tool / dedicated_server / sky_mcp）
├── assets/                 # 引擎资产（materials/textures/fonts/shapes/splash；Aurora Shader 在 engine/aurora/assets/shaders）
├── configs/                # 运行时模块清单与构建预设（modules_*.json、*_presets.json）
├── cmake/                  # 共享 CMake 脚本、三方库清单与补丁
├── docs/                   # 英文技术文档
├── openspec/               # 20 个领域主规范（openspec/specs/）、活跃变更提案与归档记录
└── python/                 # 三方库 bootstrap、预编译拉取、项目打包、shader 导出与测试脚本
```

---

## 构建目标一览

### 引擎核心与基础层 (Static / Interface Libraries)

| Target | 目录 | 主要依赖 | 说明 |
|---|---|---|---|
| `Core` | `engine/core` | `sfmt`, `rapidjson` | 基础库：数学/曲线/稀疏 `VdbTree` 体积/L0 `VirtualMemory` 与分配器（已退役 `std::pmr`）/文件/哈希/日志/并发 |
| `Framework` | `engine/framework` | `Core`, 可选 `lz4` | 应用框架：窗口/输入/资产管线（`AssetRef`/`AssetClosure`）/统一 `ReflectionVisitor`/批量 `TransformComponent`/`WorldSignal`/`WorldStreaming`/模块管理 |
| `Content.Assets.Static` / `Content.World.Static` / `Content.Builder.Static` / `Content.Editor.Documents` / `Content.Editor.Static` | `engine/content/*` | `Framework`, `Core`（Editor 链 `EditorCore`/`EditorUi`/`EditorWidgets`） | 原生分层 `.world`（`SceneStage` / Prefab）与 `Curve` 资产、离线构建与编辑文档/视图 |
| `Aurora.RHI.Interface` / `Aurora.RHI.Data.Static` / `Aurora.RHI.Static` | `engine/aurora/rhi/interface` | `Core` | Aurora RHI 接口、FrameGraph IR 与公共数据 |
| `Aurora.Renderer.Interface` / `Aurora.ResourceData.Static` / `Aurora.Core.Static` | `engine/aurora/core` | `Core`, `Aurora.RHI.Static` | FrameGraph 渲染核心、资源目录/上传、无 Slang 依赖的 Shader 解析与缓存 |
| `Aurora.Pipeline.Static` | `engine/aurora/pipeline` | `Aurora.Core.Static`, `Aurora.RHI.Static` | `SceneRenderFeature`、CSM/Clustered 光照、GPU-driven 剔除/Hi-Z、Decal/GTAO/SSR、Bloom/GI/TSAA/ToneMap、共享 Pass 声明 |
| `Aurora.ShaderCompiler.Static` | `engine/aurora/shader` | `Aurora.Core.Static`, `Aurora.RHI.Static`, `slang` | Slang Shader 编译与反射（Win32 下额外解析 `dxcompiler`） |
| `Aurora.Assets.Static` / `Aurora.Adaptor.Static` | `engine/aurora/adaptor` | `Aurora.Core.Static`, `Aurora.Pipeline.Static`, `Animation.Assets.Static`, `Framework` | 渲染资产、World 组件、RendererHost 与场景桥接 |
| `AuroraCook.Static` / `AuroraProcedural.Static` | `engine/aurora/cook` | `Aurora.Assets.Static`, `assimp`, `meshoptimizer` | 离线网格/材质/纹理烘焙与程序化建模（块压缩通过 `ImageBlockEncoderRegistry` 委托给可选插件） |
| `Aurora.Editor.Mcp.Static` | `engine/aurora/editor/mcp` | `Aurora.Assets.Static`, `AuroraProcedural.Static`, `Mcp`, `EditorCore` | Aurora 编辑器场景/程序化模型 MCP 提供方 |
| `Animation` / `Animation.Assets.Static` / `Animation.World.Static` / `Animation.Builder.Static` / `Animation.Editor.Static` | `engine/animation/*` | `Core` (+ 可选 `acl`), 资产/World 增链 `Framework` | 骨骼/剪辑/动画图核心、资产、World 适配、构建与编辑 |
| `Audio` / `Audio.Assets.Static` / `Audio.World.Static` | `engine/audio/*` | `Core`（资产/World 增链 `Framework`） | 后端无关音频核心、资产与 World 播放适配 |
| `Particle` / `Particle.Assets.Static` / `Particle.Adaptor.Static` / `Particle.Render.Static` / `Particle.Builder.Static` / `Particle.Editor.Static` | `engine/particle/*` | `Core`（资产/World 增链 `Framework`，Render 链 `Aurora`） | 5-stage CPU/GPU 粒子核心、资产、World/Aurora 渲染、构建与编辑 |
| `Weather.Interface` / `Weather` / `Weather.Assets.Static` / `Weather.Builder.Static` / `Weather.Adaptor.Static` / `Weather.Render.Static` / `Weather.RenderAdaptor.Static` / `Weather.Editor.Static` | `engine/weather/*` | `Core`（资产/World/Builder 增链 `Framework`，Render 链 `Aurora`，Editor 链 Sandbox 编辑器框架） | 天气模拟、`.wpreset` 预设与空间体积、World 会话、大气/雾/云渲染与编辑器视图 |
| `UI.Interface` / `UI` / `UI.FreeType` / `UI.Editor` | `engine/ui/*` | `Core`（`UI.FreeType` 链 `freetype`） | 渲染无关 UI 布局/控件、FreeType 字体与无头文档编辑 |
| `Physics` / `Physics.SoftBody.Interface` | `engine/physics` | `Framework` | 刚体物理与软体跨模块接口 |
| `Navigation` / `Terrain` / `Vegetation` | `engine/{navigation,terrain,vegetation}` | `Framework` | 业务特性消费方接口与共享数据类型 |
| `Network` / `Network.World.Static` | `engine/network/{core,adaptor}` | `Core` (+ 可选 `lz4`), `adaptor` 增链 `Framework` | 值句柄 `ITransport`/`TransportRegistry`、内置 `LoopbackTransport`、`NetworkHost`、复制/预测/延迟补偿与 World 集成 |
| `Script` / `Script.World.Static` | `engine/script` | `Framework` | 语言无关脚本契约、反射桥接、跨 DLL 注册表与 World 集成 |
| `Mcp` | `engine/mcp` | `Framework` | MCP 工具/资源契约、`McpSchemaBuilder` 与跨 DLL `McpRegistry` |
| `EditorCore` / `EditorUi` / `EditorWidgets` / `EditorShell` / `EditorRender` / `SandboxModule.Static` | `engine/sandbox/*` | `Core`, `Framework`, `UI`（Render 链 Aurora） | 非 Qt Sandbox 编辑器分层框架与宿主模块静态核心 |

### 引擎共享模块 (Shared Libraries / `sky_add_module`)

| Target | 说明 |
|---|---|
| `Aurora.Vulkan` / `Aurora.DX12` / `Aurora.Metal` | Aurora RHI 原生后端动态库（按平台编译，运行时 dlopen 选择） |
| `Aurora.Metadata` / `Aurora.Render` / `Aurora.ShaderCompiler` / `Aurora.Cook` / `Aurora.Render.Editor` | Aurora 元数据、运行期渲染、Slang 编译、离线烘焙与编辑器扩展模块 |
| `Content.Metadata` / `Content.World` / `Content.Builder.Module` / `Content.Editor` | Content 元数据、World 加载、离线构建与编辑器视图模块 |
| `Animation.GraphAssets` / `Animation.World` / `Animation.Builder` / `Animation.Editor` | Animation 元数据/Handler、World、构建与编辑器模块 |
| `Audio.Metadata` / `Audio.World` | Audio 元数据与 World 播放模块 |
| `Particle.Assets` / `Particle.World` / `Particle.Render` / `Particle.Builder` / `Particle.Editor` | Particle 元数据、World、Aurora 渲染、构建与编辑器模块 |
| `Weather.Metadata` / `Weather.World` / `Weather.Render` / `Weather.Builder` / `Weather.Editor` | Weather 元数据、World、Aurora 环境渲染、离线 `.wpreset` 构建与编辑器模块 |
| `Network.World` | Network World 集成模块（唯一 metadata owner 为 `NetworkWorldModule`） |
| `Script.Metadata` / `Script.World` | Script 元数据与 World 集成模块 |
| `SandboxModule` | Sandbox 编辑器 Shell/应用装配模块（由 `SandboxEditor` 运行时加载） |

### 可执行文件

| Target | 目录 | 说明 |
|---|---|---|
| `SandboxEditor` | `engine/sandbox/app` | 非 Qt 引擎自绘 Sandbox 编辑器可执行程序（`-DSKY_BUILD_SANDBOX=ON`） |
| `AssetTool` | `tools/asset_tool` | 无状态批处理 CLI：`--cook-all`、`--cook-ids`、`--export-scene`、`--audit-products`、`--migrate` |
| `SkyMcpBridge` | `tools/sky_mcp` | 零 Python 依赖的原生 C++ MCP `stdio` 桥接程序（启用 `SKY_BUILD_MCP` 时构建，链 `SkyMcpBridge.Static` + `McpIpc.Static`） |
| `SkyDedicatedServer` | `tools/dedicated_server` | 桌面专用多人服务器（链 `SkyDedicatedServer.Static`，承载云控面 `ControlPlaneService` / 可选 `AsioControlServer` 与 `ClusterNode`，由 `SKY_BUILD_NETWORK=ON` 门控） |
| `ShaderCookTool` / `ShaderHeaderTool` | `engine/aurora/shader` | 离线 Shader 产品烘焙工具 / 独立 variant schema 工具（`SKY_DEVELOP=ON` 时构建） |

> 注：运行时宿主 `Launcher` 已由项目持有（位于 `<Project>/native`，由 `engine/templates/launcher/` 模板生成），引擎仓库本身不再构建 `Launcher` 可执行文件。旧 Qt5 `Editor`、`ShaderTool`、`AssetBuilder`、`SkyImageViewer` 已移除。

### 插件 (`plugins/plugins.json` 全部 12 个)

| 插件目录 | 开关 | 默认 | 主要 Target | 主要外部依赖 |
|---|---|---|---|---|
| `jolt` | `SKY_BUILD_JOLT` | `ON` | `JoltPhysicsModule`, `JoltPhysics.Builder`, `JoltPhysicsRenderModule` | `jolt` |
| `recast` | `SKY_BUILD_RECAST` | `ON` | `RecastNavigation`, `SkyNavigation.Builder`, `RecastNavigation.Editor` | `recast` |
| `terrain` | `SKY_BUILD_TERRAIN` | `ON` | `TerrainRender`, `Terrain.Adaptor`, `SkyTerrain.Builder`, `NavigationTerrain`, `TerrainPhysics` | — |
| `vegetation` | `SKY_BUILD_VEGETATION` | `ON` | `VegetationRender`, `Vegetation.Adaptor`, `VegetationTerrain` | — |
| `pvs` | `SKY_BUILD_PVS` | `ON` | `PVS.Core` (静态库) | — |
| `audio` | `SKY_BUILD_AUDIO` | `ON` | `AudioModule`, `SkyAudio.Builder` | `miniaudio` |
| `console` | `SKY_BUILD_CONSOLE` | `ON` | `ConsoleModule` | — |
| `network` | `SKY_BUILD_NETWORK_PLUGIN` | `ON` | `Network.Transport.Udp.Static` / `Network.Transport.Udp`；开启 `SKY_BUILD_NETWORK_STREAM=ON` 时追加 `Network.Transport.Stream.Static` / `Network.Transport.Stream` | `enet`（可选 `asio`, `openssl`） |
| `softbody` | `SKY_BUILD_SOFTBODY` | `ON` | `SoftBody.Assets`, `SoftBody.World`, `SoftBody.Builder`, `SoftBody.Editor` | — |
| `python` | `SKY_BUILD_PYTHON` | `OFF` | `PythonScript.Static`, `PythonModule` | `cpython` (+ 可选 `openssl`) |
| `usd` | `SKY_BUILD_USD` | `OFF` | `SkyUsd.Core`, `SkyUsd.Metadata`, `SkyUsd.Exporter`, `SkyUsd.Editor`（仅导出，`requires_editor: true`） | `usd`, `onetbb` |
| `mcp` | `SKY_BUILD_MCP` | `OFF` | `McpIpc.Static`, `McpServer.Static`, `McpModule`, `McpEditor.Static`, `McpEditorModule`（需 `SKY_DEVELOP=ON`） | — |

> 注：LZ4 压缩已内置在 `Framework`（`cmake/options.cmake` 的 `SKY_BUILD_COMPRESSION=ON`），FreeType UI 字体适配位于 `engine/ui/freetype`（`SKY_BUILD_FREETYPE=ON`），两者不再有 `CompressionModule` 或 `FreeTypeModule` 插件。

### 插件编译配置管理

- `plugins/plugins.json` 是插件编译配置的统一入口，定义 `name`、`dir`、`cmake_var`、`enabled` 及可选 `requires_editor`
- `cmake/plugin_switches.cmake` 在顶层配置阶段读取该文件生成 CMake cache 变量；`plugins/CMakeLists.txt` 仅在对应开关为 `ON` 时 `add_subdirectory(<dir>)`
- `requires_editor: true`（如 `usd`）要求同时开启 `SKY_BUILD_SANDBOX=ON`
- 编译开关与运行时装载分离：运行时模块加载由 `configs/modules_game.json`、`configs/modules_editor.json`、`configs/modules_asset_tool.json`、`configs/modules_asset_audit.json` 管理

### 常见测试目标 (`-DSKY_BUILD_TEST=ON`)

托管 CI 仅运行无 GPU/非 locale 的 CPU 测试（`ctest -LE '^(gpu|locale)$'`）；需真实 GPU/显示的测试标为 `LABELS gpu`：

- 基础/框架：`CoreTest`, `FrameworkTest`, `CMakeSourceOwnership`
- Content / Animation / Audio / Particle / Weather / Script / MCP：`Content.AssetsTest`, `Content.WorldTest`, `Content.BuilderTest`, `Content.EditorTest`, `AnimationTest`, `Animation.AssetsTest`, `Animation.WorldTest`, `AudioTest`, `Audio.AssetsTest`, `Audio.WorldTest`, `Particle.AssetsTest`, `Particle.WorldTest`, `Particle.RenderTest`, `WeatherTest`, `Weather.InterfaceTest`, `Weather.AssetsTest`, `Weather.WorldTest`, `Weather.ModuleTest`, `Weather.RenderTest`, `Weather.RenderAdaptorTest`, `Weather.BuilderTest`, `Weather.EditorTest`, `Weather.NativeTest` (`gpu`), `ScriptTest`, `McpTest`, `McpServerTest`, `McpEditorTest`, `SkyMcpBridgeTest`
- Aurora：`Aurora.RHI.CpuTest`, `Aurora.RHITest` (`gpu`), `Aurora.CoreTest`, `Aurora.Core.GpuTest` (`gpu`), `Aurora.ShaderTest`, `Aurora.Shader.GpuTest` (`gpu`), `Aurora.PipelineTest` (+ 6 分片 `Aurora.PipelineTest.ShaderTargets.0..5`), `Aurora.Pipeline.GpuTest` (`gpu`), `Aurora.AdaptorTest`, `Aurora.CookTest`, `Aurora.EditorMcpTest`, `Aurora.Renderer.*Test` / `Aurora.Renderer.GpuSubmissionTest` (`gpu`)
- UI / Sandbox：`UICoreTest`, `UITextTest`, `UIEditorTest`, `UITextFreeTypeTest`, `EditorCoreTest`, `EditorWidgetsTest`, `EditorShellTest`, `EditorRenderTest`, `SandboxProjectTest`, `SandboxProject.LocaleTest` (`locale`)
- Network / Plugins / Tools：`NetworkTest`, `NetworkWorldTest`, `NetworkUdpTransportTest`, `NetworkStreamTransportTest`, `DedicatedServerTest`, `JoltPhysicsTest`, `RecastNavigationTest`, `SoftBody.*Test`, `TerrainPluginTest`, `TerrainAdaptorTest`, `VegetationPluginTest`, `VegetationAdaptorTest`, `PVSTest`, `AudioBackendTest`, `AudioBuilderTest`, `PythonRuntimeTest`, `SkyUsd.*Test`

---

## CMake 编译选项 (`cmake/options.cmake` + `plugins/plugins.json`)

| 选项 | 默认 | 来源 | 说明 |
|---|---|---|---|
| `SKY_BUILD_SANDBOX` | `OFF` | `options.cmake` | Sandbox 编辑器（自动置 `SKY_DEVELOP=ON`） |
| `SKY_BUILD_TOOL` | `OFF` | `options.cmake` | 工具构建开关（自动置 `SKY_DEVELOP=ON`） |
| `SKY_DEVELOP` | `OFF` | `options.cmake` | 独立于配置类型的开发期能力开关 |
| `SKY_BUILD_TEST` | `OFF` | `options.cmake` | 单元测试与 `ctest` |
| `SKY_MODULE_PACKAGING` | `dynamic` | `options.cmake` | 模块打包模式：`dynamic` / `static` |
| `SKY_USE_TRACY` | `OFF` | `options.cmake` | Tracy 性能分析 |
| `SKY_MATH_SIMD` | `OFF` | `options.cmake` | SIMD 数学优化 |
| `SKY_DETERMINISTIC_FP` | `OFF` | `options.cmake` | 跨平台确定性浮点（禁用 FMA contraction） |
| `SKY_ANIMATION_ACL` | `ON` | `options.cmake` | ACL2 动画压缩 |
| `SKY_BUILD_ANIMATION` | `ON` | `options.cmake` | Animation World 与编辑器集成 |
| `SKY_BUILD_PARTICLE` | `ON` | `options.cmake` | Particle 资产、World、渲染与工具集成 |
| `SKY_BUILD_WEATHER` | `ON` | `options.cmake` | Weather 资产、World、渲染、构建与编辑器集成 |
| `SKY_BUILD_NETWORK` | `ON` | `options.cmake` | Network World 集成与 `SkyDedicatedServer` |
| `SKY_BUILD_NETWORK_STREAM` | `OFF` | `options.cmake` | Asio + OpenSSL TCP/mTLS/WebSocket 传输与 HTTP 控制面 |
| `SKY_BUILD_COMPRESSION` | `ON` | `options.cmake` | Framework 内置 LZ4 压缩 |
| `SKY_BUILD_FREETYPE` | `ON` | `options.cmake` | FreeType UI 字体适配 (`engine/ui/freetype`) |
| `SKY_PYTHON_SSL` | `OFF` | `options.cmake` | Python `ssl`/`_hashlib` 静态 OpenSSL 支持 |
| `SKY_BUILD_*` (12 个插件) | 见上表 | `plugins/plugins.json` | 各自插件的编译开关 |

---

## 三方库速查 (`cmake/thirdparty.json`)

### 核心与测试依赖

| 包名 | 版本 | 类型 | 用途 |
|---|---|---|---|
| `sfmt` | `1.5.4` | static | SIMD 随机数生成 |
| `rapidjson` | `v1.1.0` | header-only | JSON 解析与序列化 |
| `googletest` | `v1.17.0` | static | 单元测试框架 |
| `lz4` | `v1.10.0` | static | Framework 内置 LZ4 压缩 (`SKY_BUILD_COMPRESSION`) |
| `zlib` | `v1.3.1` | static | 通用压缩依赖 |

### 渲染与 UI 依赖

| 包名 | 版本 | 类型 | 用途 |
|---|---|---|---|
| `vulkan_headers` | `v1.4.348` | header-only | Vulkan 头文件 |
| `vma` | `v3.2.1` | header-only | Vulkan Memory Allocator |
| `d3d12ma` | `v3.1.0` | static | D3D12 Memory Allocator (Win32) |
| `dxcompiler` | `v1.9.2602` | shared/dll | HLSL→DXIL 运行期加载 (Win32, `engine/aurora/shader`) |
| `slang` | `v2026.19` | static | Aurora Slang Shader 编译器 |
| `freetype` | `VER-2-13-3` | static | UI 字体光栅化 (`SKY_BUILD_FREETYPE`) |
| `nanosvg` | pinned commit | header-only | Sandbox 编辑器 SVG 图标光栅化 |

### Cook / 资产 / 动画依赖

| 包名 | 版本 | 类型 | 用途 |
|---|---|---|---|
| `assimp` | `v6.0.2` | shared | 模型导入 |
| `meshoptimizer` | `v0.23` | static | 网格优化与简化 |
| `stb` | pinned commit | header-only | 图像加载 |
| `astc` | `5.7.0` | static | ASTC 纹理压缩插件 (`SKY_BUILD_TEXCOMP_ASTC`, `plugins/texcomp/astc`) |
| `bc7enc_rdo` | pinned commit | static | BC7 纹理压缩插件 (`SKY_BUILD_TEXCOMP_BC`, `plugins/texcomp/bc`, 默认排除出 prebuilt 验证) |
| `acl` | `v2.1.0` | header-only | 动画压缩 (`SKY_ANIMATION_ACL`) |

### 插件与可选依赖

| 包名 | 版本 | 开关 / 用途 |
|---|---|---|
| `jolt` | `v5.6.0` | `SKY_BUILD_JOLT` |
| `recast` | `v1.6.0` | `SKY_BUILD_RECAST` |
| `miniaudio` | `0.11.25` | `SKY_BUILD_AUDIO` |
| `enet` | `v2.7.0` | `SKY_BUILD_NETWORK_PLUGIN` (`Network.Transport.Udp`) |
| `asio` | `asio-1-30-2` | `SKY_BUILD_NETWORK_STREAM` (`Network.Transport.Stream` / `AsioControlServer`) |
| `openssl` | `openssl-3.0.18` | `SKY_BUILD_NETWORK_STREAM` / `SKY_PYTHON_SSL` |
| `gns` / `protobuf` | `v1.6.1` / `v21.12` | 可选三方包条目（`cmake/thirdparty.json` 保留） |
| `cpython` | `v3.13.9` | `SKY_BUILD_PYTHON` |
| `usd` / `onetbb` | `v26.11.1` / `v2021.12.0` | `SKY_BUILD_USD` (仅导出，桌面 Develop + Editor) |
| `tracy` | `v0.11.1` | `SKY_USE_TRACY` |
| `ios-cmake` | `4.5.0` | iOS 交叉编译工具链 |

### Patches (`cmake/patches/`)

当前补丁包：`acl`, `asio`, `astc`, `bc7enc_rdo`, `gns`, `jolt`, `rapidjson`, `recast`, `sfmt`, `slang`, `stb`, `tracy`（另有 `openssl_generated_3.0.18.zip`）。

---

## 模块加载配置 (`configs/`)

- `configs/modules_game.json`：游戏运行时模块清单（`Content.*`, `Aurora.*`, `Animation.World`, `Particle.*`, `Weather.*`, `Audio.*`, `Script.*`, `JoltPhysics*`, `RecastNavigation`, `SoftBody.*`, `TerrainRender`, `VegetationRender` 等，均不含编辑器与 MCP）
- `configs/modules_editor.json`：Sandbox 编辑器模块清单（在运行时基础上加入 `SandboxModule`, `Aurora.Cook`, `Aurora.Render.Editor`, `Content.Builder.Module`, `Content.Editor`, 各子系统 `*.Builder`/`*.Editor`, 可选 `SkyUsd.*` 与 `McpModule`/`McpEditorModule`）
- `configs/modules_asset_tool.json`：`AssetTool` 离线批处理模块清单（仅加载 `*.Metadata`、各领域 `*.Builder`、`Aurora.Cook` 与可选 `SkyUsd.Exporter`，不加载渲染器或编辑器 UI）
- `configs/modules_asset_audit.json`：产物只读审计配置

---

## 资产与 Shader 管线

- **资产源码与产物**：每目录 `assets.jsonl` 为唯一身份真源（`assets.db` 已移除）；产物为二进制 `SPRD v3`（`Intermediate/cooked/<target>/<uuid[0:2]>/<uuid>.bin`，64B 前缀 + 独立校验 Header/Bulk，由 `BulkIoService` 提供无句柄分片流式读取）与二进制 `SCAT v1` `catalog.bin`；单资产加载与传递依赖解耦（`LoadAsset` 只加载单资产，传递闭包需显式调用 `LoadAssetClosure`）；`CookConfig` 解析引擎与项目 `configs/cook_targets.jsonc` 反射域配置（含 `extends` 继承）；`CookEngine` + `AssetDdc`（`cache/ddc/v1/`）提供拓扑波次并行烘焙、SHA-256 增量缓存与孤儿产物回收；`AssetExecutor` 使用 `ioPool` / `loaderPool` / 懒启动 `cookPool` 三线程池；`AssetTool pack` / `audit --package` 统一承担闭包裁剪、`SKYPGK2`（`package.meta` + `<group>NNN.pkg`）零临时落盘打包与 Shipping 审计。
- **Shader 资源与缓存**：Aurora Shader 位于 `engine/aurora/assets/shaders/`（内置 `aurora/materials/{Unlit,Lit,LitPbr,Transparent,Water,BuildingFacade,Shadow,Motion}.slang` 及各类管线 `.slang`/`.slangh`）；`engine/aurora/resources.json` 与插件 `plugin.json` 声明统一资源清单；`ShaderHeaders.Update`/`Check` 维护 `.h` → `.slangh` 导出；`ShaderResources.Stage` 负责开发部署；缓存采用双轨架构（开发期无锁 `ShaderLocalCache` DDC vs 发布期只读 `PRODUCTS` `index.bin` v10）。详见 `docs/features/shader-system.md`。
- **纹理压缩**：`AuroraCook.Static` 不直链任何压缩库，通过跨 DLL `ImageBlockEncoderRegistry` 委托给可选桌面开发期插件 `plugins/texcomp/bc`（`TexComp.BC` / `bc7enc_rdo`，`SKY_BUILD_TEXCOMP_BC`）与 `plugins/texcomp/astc`（`TexComp.ASTC` / `astc-encoder`，`SKY_BUILD_TEXCOMP_ASTC`）；两插件默认关闭，缺少所需编码器时烘焙 fail-closed 报错。

---

## 渲染后端

| 后端 | 平台 | 状态 |
|---|---|---|
| Vulkan (`Aurora.Vulkan`) | Win32, macOS, Linux, Android, HarmonyOS | 主要后端 |
| DX12 (`Aurora.DX12`) | Win32 | 支持 |
| Metal (`Aurora.Metal`) | macOS, iOS | 支持 |

---

## Python 工具链

| 脚本 | 说明 |
|---|---|
| `python/third_party.py` | 三方库源码拉取、补丁与构建（`-o` 必填，`3RD_PATH=<out>/<platform>`） |
| `python/third_party_fetch.py` | 拉取 `cmake/thirdparty_prebuilt.json` 锁定的预编译三方 SDK |
| `python/package_project.py` | 创建项目、生成 `<Project>/native` 工程、执行 `AssetTool` / Shader Cook 与打包 |
| `python/shader_headers.py` | 导出/校验共享 C++ `.h` → `.slangh` 头文件 |
| `python/module_resources.py` | 收集模块 `resources.json` / `plugin.json` 资源清单 |
| `python/run_gpu_tests.py` | 执行本地 `LABELS gpu` 测试目标 |
| `python/tests/test_cmake_source_ownership.py` | 验证生产源码单一编译 owner 契约 |

---

## 依赖关系图 (简化)

```text
Core ← Framework ← Content.{Assets,World,Builder,Editor}
                 ← Aurora.{Core,Pipeline,Assets,Adaptor,Render,Cook,Render.Editor}
                 ← Animation / Audio / Particle / Weather / Network / Script / Mcp
                 ← Physics / Navigation / Terrain / Vegetation ← plugins/*
                 ← EditorCore / EditorUi / EditorWidgets / EditorShell / SandboxModule ← SandboxEditor

Aurora.RHI.Static ← Aurora.{Vulkan,DX12,Metal}
Aurora.RHI.Static ← Aurora.Core.Static ← Aurora.Pipeline.Static ← Aurora.Adaptor.Static
Aurora.Core.Static ← Aurora.ShaderCompiler.Static (Slang)
```
