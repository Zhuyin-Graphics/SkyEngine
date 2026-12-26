# OpenSpec 入口

当前规范按 **20 个引擎/插件子系统领域** 1:1 维护：`specs/` 保存已接受的主契约，`changes/` 保存进行中或已排期的活跃变更，`changes/archive/` 保留近月（`2026-12-*`）归档记录（更早历史可从 Git 检索），`backlog/` 存放尚未展开的草案。领域用于文档归属；core、assets、adaptor、builder、editor 的代码边界由各主规范与仓库 `AGENTS.md` 共同约束。

2026-12-26 同步基线（基于 `refactor/asset-system-v3`）：Asset System V3 全部 5 个阶段已落地归档（`2026-12-23-refactor-asset-vfs-identity-and-metadata-roles`、`2026-12-23-redesign-asset-dependency-graph-and-sprd-v3`、`2026-12-23-redesign-unified-cook-engine-and-ddc`、`2026-12-23-redesign-runtime-bulk-io-and-hot-reload`、`2026-12-23-redesign-cpp-packager-and-platform-parity`），主规范完成跨领域去重与 V2 术语清理，共 **20 个子系统主规范** 与 **14 个活跃变更**（0 份 backlog 草案）。旧 capability / 旧领域名映射保留在 [capability-map.json](capability-map.json)。

## 当前活跃变更（14）

| 方向 | 活跃变更 | 状态与说明 |
| --- | --- | --- |
| 渲染与 Shader | [aurora-renderer-platform-parity](changes/aurora-renderer-platform-parity/tasks.md)、[refactor-aurora-target-shader-artifacts](changes/refactor-aurora-target-shader-artifacts/tasks.md)、[refactor-aurora-slang-usage](changes/refactor-aurora-slang-usage/tasks.md)（`blocked-on-prereq`）、[aurora-renderer-extensions](changes/aurora-renderer-extensions/proposal.md)（`debt-record`）、[aurora-metal-bindless-descriptor-heap](changes/aurora-metal-bindless-descriptor-heap/proposal.md)（`debt-record`） | 跨平台 GPU/材质验收矩阵、Slang 编译会话与产物 ABI 收口、扩展与 Metal tier2 bindless 债务记录 |
| 平台与脚本 | [linux-platform-support](changes/linux-platform-support/tasks.md)、[add-harmonyos-platform](changes/add-harmonyos-platform/tasks.md)、[add-android-python-runtime](changes/add-android-python-runtime/tasks.md)、[add-python-ssl](changes/add-python-ssl/tasks.md)（`blocked-on-prereq`）、[add-csharp-script-backend](changes/add-csharp-script-backend/tasks.md)（`deferred`） | Linux / HarmonyOS 平台交付、Android CPython 与 OpenSSL/TLS 设备验收、C# 脚本后端（Phase 2） |
| 核心与 IO | [add-common-async-io](changes/add-common-async-io/tasks.md) | 基于 Asset V3 的 Core WDRR 有界 IO 调度与子 Bulk 块流式扩展 |
| 物理 | [add-physics-collider-authoring](changes/add-physics-collider-authoring/tasks.md) | 物理碰撞体 authoring 工具与编辑器闭环 |
| 地形与植被 | [terrain-editor-tools](changes/terrain-editor-tools/tasks.md)、[vegetation-editor-tools](changes/vegetation-editor-tools/tasks.md) | 地形/植被编辑器笔刷与 authoring 工具（前置渲染均已归档，现已解锁为 `active`） |

未展开草案说明见 [backlog/README.md](backlog/README.md)（当前 0 份待展开草案）。

## 20 个子系统主规范

| 领域 | 覆盖范围与原合并领域 | 行数 | 需求数 |
| --- | --- | ---: | ---: |
| [core](specs/core/spec.md) | Core 基础库、ECS/Graph/Curve、VFS/Positional IO/`SKYPGK2`/Win32 长路径、`BinaryCodec`、Async、Reflection、Engine Budget、Console、VDB | 96 | 10 |
| [world](specs/world/spec.md) | World/Actor/Component、`WorldSubSystemRegistry`、`WorldSignal` 总线与 `Name` 拓扑调度、PVS 可见性与 Content 加载接缝、Transform 批处理 | 101 | 10 |
| [assets](specs/assets/spec.md) | 资产挂载与 `assets.jsonl`、强/软 `AssetRef` & `AssetBulkCodec`、非阻塞 `LoadAssetClosureAsync`、Content（Layered `.world`/`.curve`）、`SPRD v3`/`SCAT v2`/`BulkIoService`/`CookConfig`/`CookEngine`/`AssetDdc v2`/`AssetTool` | 79 | 8 |
| [build](specs/build/spec.md) | CMake 单一编译归属、模块分层与 `configs/modules.json`（7 角色 / 5 宿主视图）、进程常驻会话、测试分层与六端打包门禁 | 60 | 6 |
| [platform](specs/platform/spec.md) | 桌面/移动窗口、输入/Hover Tooltip 钩子、原生文件/进程、Apple/Android/HarmonyOS 平台服务与 `BundleFS`/`UserDataFS` 隔离 | 60 | 6 |
| [aurora-rhi](specs/aurora-rhi/spec.md) | Vulkan/DX12/Metal RHI、FrameGraph（TBDR/Aliasing/GPU-Driven）、Slang Technique、`ShaderDistribution` v2 与双轨 Shader 缓存 | 91 | 6 |
| [aurora-renderer](specs/aurora-renderer/spec.md) | RenderSceneBridge/Render ECS、骨骼渲染解耦、Render Stages、光照/GI/TSAA/天气渲染与网格材质资源 | 79 | 5 |
| [editor](specs/editor/spec.md) | LayeredSceneDocument、CommandService、EditorHostServices/PIE、ActionRegistry/PanelProvider/UiSkin、ReflectedFormView、资产与视口 | 90 | 6 |
| [ui](specs/ui/spec.md) | `UIElement` 布局/输入/文本/滚动、`UIDocument`、`TooltipHost` 与 CPU `UISharedTextureRegistry` | 77 | 5 |
| [mcp](specs/mcp/spec.md) | 引擎 MCP 契约与注册表、原生 C++ `SkyMcpBridge`、场景/程序化模型/材质/动画（含 Notify/Montage）/粒子 MCP 工具 | 69 | 5 |
| [animation](specs/animation/spec.md) | Core 动画/Graph v3/IK、离线 Authoring、`.skeleton`/`.anim` v5/Notify States/Montage、三阶段并行求值、动态 Socket 切换与 Follower 姿态共享 | 65 | 6 |
| [particle](specs/particle/spec.md) | 5 阶段多发射器粒子模型、纯反射资产/编辑器、变长 GPU 编译、子发射器 DAG、Aurora RDG Compute 与 `WorldSignal` 规则 / `ParticleCueComponent` | 47 | 4 |
| [audio](specs/audio/spec.md) | `engine/audio/{core,assets,adaptor}` 核心/`AUDC v1` Bulk 资产/World 会话、`Presentation` 空间播放与 `AudioCueBankComponent`、`plugins/audio` miniaudio 后端及 Builder | 51 | 5 |
| [weather](specs/weather/spec.md) | 天气状态/预设（`.wpreset`）/图层覆盖与空间体积、环境快照绑定、大气/云/雾/天体光照渲染、`Weather.Editor` 非破坏实时预览（独立于 Particle） | 70 | 7 |
| [network](specs/network/spec.md) | `engine/network/{core,adaptor}`（`Network.Metadata` + `Network.World`）传输/复制/预测/滞后补偿、`plugins/network`（ENet/Asio）与 `tools/dedicated_server` | 61 | 6 |
| [script](specs/script/spec.md) | 统一脚本抽象与生命周期管理、`plugins/python` 嵌入式 CPython 运行时与绑定 | 52 | 5 |
| [physics](specs/physics/spec.md) | `engine/physics` 抽象契约、`plugins/jolt`（`JoltPhysics.Metadata` + 刚体/角色/查询）与 `plugins/softbody` 软体模拟 | 61 | 6 |
| [navigation](specs/navigation/spec.md) | `engine/navigation` 几何/障碍/Crowd 接口与 `plugins/recast`（`RecastNavigation.Metadata`、`NaviMesh` v3 Bulk、分块流式、动态障碍、DetourCrowd 与无头 Builder） | 60 | 6 |
| [terrain](specs/terrain/spec.md) | `engine/terrain` 高度场接口、`plugins/terrain`（`Terrain.Metadata`、`TerrainAsset` v2 Bulk、流式加载、物理/导航桥接与 Aurora Clipmap/GPU-Driven 渲染） | 60 | 6 |
| [vegetation](specs/vegetation/spec.md) | `engine/vegetation` 地表与散布契约、`plugins/vegetation`（`Vegetation.Metadata`、`VegetationAsset` v2 Bulk、反射 Builder、地形桥接与 Aurora GPU 实例化渲染） | 60 | 6 |

## 维护规则

1. **严格复用 20 个标准领域**：新变更的 proposal 与 `specs/<domain>/spec.md` 必须使用上述 canonical domain ID，不得重新拆分出细粒度叶子 spec 目录。
2. **保持精简与高密度**：主 spec 参照 `animation` / `particle` 范式，仅描述有效架构不变量、模块归属、公共接口契约与可验证场景，不堆积实现流水账或已退役契约。
3. **验证命令**：修改规范或活跃变更后必须通过严格校验：

```sh
openspec list
openspec validate --all --strict
```
