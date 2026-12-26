---
name: skyengine-aurora-reference
description: Quick index of Aurora module ownership, the production FrameGraph renderer, shared shader declarations, techniques, resource packaging and test targets.
metadata:
  source: aurora implementation (2026-12-21)
  audience: contributors
---

# Aurora 架构速查

Aurora 属于 foundation，接口与实现均位于 `engine/aurora`。命名空间为 `sky::aurora`。
旧 RenderGraph / `PipelinePass` / `ScenePass` 类模板及 `RenderViewport`/`ClientViewport` 均已移除；生产与测试统一走 FrameGraph 架构。历史 change 不是当前 API 清单。

## 模块与入口

| 目录 | 主要 Target | 职责 |
|---|---|---|
| `rhi/interface` | `Aurora.RHI.Interface`, `Aurora.RHI.Data.Static`, `Aurora.RHI.Static` | RHI 接口、后端执行边界与 FrameGraph 声明/冻结/分析 IR（`FrozenFrameGraph` / `IRenderBackend` / `BackendFrameSlot` / `DirectFrameContext`） |
| `rhi/{vulkan,dx12,metal,common}` | `Aurora.Vulkan`, `Aurora.DX12`, `Aurora.Metal` | 原生资源、后端 frame compiler/encoder 与共享提交生命周期 |
| `core/include/aurora/renderer` | `Aurora.Renderer.Interface` | Renderer 公共协议（仅接口 target） |
| `core/src/renderer` | `Aurora.Core.Static`, `Aurora.ResourceData.Static` | prepare、`FrameOrchestrator`、`RendererHost`、`RenderResourceManager`/`RenderResourceHost`/`UnifiedGeometryPool`、`FrameComposer` 与 graph 实现 |
| `world_bridge` | `Aurora.WorldBridge.Interface` | 零 Framework 的场景扩展与灯光输入契约头（`ISceneRenderExtensionSource` / `ISceneLightInputProvider` / `SceneRenderExtensionSourceRegistry`） |
| `core/include/aurora/shader` | `Aurora.Core.Static` | 无 Slang 依赖的声明、technique、uniform、source inventory、resolver 与双轨缓存（`ShaderLocalCache` / `ShaderCacheService`） |
| `shader` | `Aurora.ShaderCompiler.Static`, `Aurora.ShaderCompiler`, `ShaderCookTool`, `ShaderHeaderTool` | Slang 编译输出 SPIR-V / DXIL / MSL 及离线 shader 工具 |
| `pipeline` | `Aurora.Pipeline.Static` | `SceneRenderPipeline`/`SceneRenderFeature`、`TextureToScreenFeature`、CSM/Clustered 光照、GPU-driven 剔除/Hi-Z、Decal/GTAO/SSR、Bloom/GI/TSAA/Highlight 及具体 Pass 共享声明头 |
| `adaptor` | `Aurora.Assets.Static`, `Aurora.Adaptor.Static` | 渲染资产编解码/反射、Framework/World 组件对接、`RenderHostDriver`、`AssetResourceFeeder` 与 `RenderSceneBridge`（单向依赖 Pipeline） |
| `runtime` | `Aurora.Metadata`, `Aurora.Render` | 唯一持久 metadata owner 与运行期渲染模块入口 |
| `cook` | `AuroraCook.Static`, `AuroraProcedural.Static`, `Aurora.Cook` | 离线网格/材质/纹理烘焙与程序化几何生成 |
| `editor` & `editor/mcp` | `Aurora.Render.Editor`, `Aurora.Editor.Mcp.Static` | 编辑器渲染预览/材质编辑视图与 Aurora 场景/程序化模型 MCP 提供方 |
| `assets/shaders` | (`ShaderResources.Stage`) | 统一的 Aurora Slang shader 源、companion 与持久化 `.slangh` |

Core 不依赖 Pipeline、Framework 或 shader compiler。Shader compiler 依赖 Core/RHI；RHI 不反向依赖 compiler。
不创建第二套 renderer core/adaptor/runtime，也不创建 Aurora 业务 plugin。

## 生产渲染路径

宿主通过核心层 `RendererHost`（`aurora/renderer/RendererHost.h`）驱动唯一 Renderer producer，adaptor 层由 `RenderHostDriver` / `AssetResourceFeeder` / `RenderSceneBridge` 负责 World/资产对接并产生 owned `FramePacket`；CPU prepare
冻结场景/视图数据，coordinator 解析精确资源版本并用 `FrameComposer` 组合已注册 `IFrameGraphFeature` 的 FrameGraph。
后端编译、录制、提交与完成退休沿 `IRenderBackend`（`BackendFrameSlot`）与 `FrameOrchestrator` 协议进行。
`RegisterScenePass` 显式注册场景 feature；没有注册时不存在隐式 scene raster fallback。

Scene 的 technique 由 queue Tag 匹配；无匹配省略 draw，重复/歧义显式失败。材质定义各 stage 的
source/entry 与生成 schema 的 canonical Key/Value；aliases 仅作旧数据迁移输入；Material 拥有 set 2，Feature 的 Batch 输入属于 set 3。
FullScreen/Compute 直接使用 technique，可省略 Batch；活跃反射输入缺失仍必须报错。
`FrameComposer` 与 `FrameGraphServices`（`ResolveMeshDraw` / `ResolveMaterialBinding`）处理几何、资源版本和 owned 数据，不决定通用材质布局。共享 Pass 声明头（`engine/aurora/pipeline/shaders/*.h`）由 C++ 直接包含，并导出持久化 `.slangh` 供 Slang 使用。

## 共享声明和资源绑定

| 层级 | set | 内容 |
|---|---|---|
| Global | 0 | 跨 View 的帧数据；内置为 time/delta |
| Pass | 1 | 具体 Pass 声明的输入，相机/View 可选 |
| Material | 2 | 材质常量、纹理与 sampler；包含整个材质接口 |
| Batch | 3 | 逐 draw 的 Feature 输入，包含变换、surface 与 skin palette |

权威 `.h` 的字段/资源清单生成 C++ 类型、typed slots 和描述元数据。
`python/shader_headers.py` 导出持久化 `.slangh`；实际 shader reflection 验证字段和资源布局。
`RgBlockDesc` 用于布局元数据/校验，不生成 HLSL 或独立 ResourceGroupLayout。
`aurora/renderer/PassResourceBindings.h` 校验实际 shader 使用与显式 dynamic policy；失败保持原绑定。
Metal 的 native buffer/texture/sampler 映射取自对应后端反射，不从声明顺序或 set 编号猜测。

## 模块资源与打包

- Aurora：`engine/aurora/assets/shaders/aurora/...`；插件：`plugins/<owner>/assets/shaders/<owner>/...`。
- `resources.json` 声明 roots、依赖、include roots、exports 和 programs；统一 inventory 校验重名和大小写冲突。
- C++ 包含 `.h`，shader 包含 `.slangh`。`ShaderHeaders.Update/Check` 更新/检查持久化导出；C++ 编译不依赖 Slang 或导出执行。
- `ShaderResources.Stage` 按 canonical 相对路径部署；项目 cook 聚合选中 owner 的产品，每个 target 一份 index。
- `ShaderHeaderTool` 仅保留独立 variant schema 生成；`ShaderCookTool` 生成 shader cache。
- 内置材质程序：`aurora/materials/{Unlit,Lit,LitPbr,Transparent,Water,BuildingFacade,Shadow,Motion}.slang`；管线程序：`aurora/pipeline/{ToneMap,Bloom,Tsaa,SceneGi,SceneVct,SceneCopy,SceneSkyEnvironment,GpuCull,HiZDownsample,Decal,Gtao,Ssr,SelectionMask,SelectionOutline}.slang`。
- **双轨 Shader 缓存**（`2026-12-12-redesign-aurora-shader-cache`）：
  - **Track 1 — 开发/增量 Cook 本地 DDC (`ShaderLocalCache`)**：内容寻址、无全局锁目录 `<Platform::GetCachePath()>/shaders/v1/<platform>-<target>/{meta,artifacts,blobs}/`，记录逐 shader 静态闭包与 Slang 实际观测依赖 `depHashes`，支持坏条目自愈与有界 mtime LRU 淘汰（默认桌面 512 MiB / 移动端 128 MiB）；`DEVELOPMENT` 模式支持桌面与移动 `SKY_DEVELOP=1` 构建，查找顺序为 `L0 RAM (ShaderCacheService) -> 可选 L2 只读 products seed -> L1 本地 DDC -> L3 Slang 编译`。
  - **Track 2 — 发布只读产物 (`PRODUCTS`)**：打包于 `<bundle>/products/shaders/`（`distribution.json` + `<target>/index.bin` v10 + `blobs/`），零源码、零 Slang、严格 fail-closed；`ShaderCacheService`（跨 DLL `Singleton`）提供进程级 L0 LRU 与只读索引缓存。
- 材质 payload v4 / instance v2 记录显式 stages、canonical typed values；schema 来自完整 Group 2 声明和 S 开关。shader cache v10 / usage v3 保留 V/P/S、逐 stage lowering 与完整选择白名单。旧产品需重新 cook。

详见 `docs/features/shader-system.md` 与 `docs/aurora/shader-design-and-migration.md`。

## 验证入口与限制

| target | 内容 |
|---|---|
| `Aurora.RHI.CpuTest` / `Aurora.RHITest` (`gpu`) | RHI 接口、FrameGraph 分析、后端资源与提交 |
| `Aurora.CoreTest` / `Aurora.Core.GpuTest` (`gpu`) | 资源、technique/uniform、资源 inventory、双轨 shader cache/product lookup |
| `Aurora.ShaderTest` / `Aurora.Shader.GpuTest` (`gpu`) | Slang 编译/反射、后端 shader、source bundle、DDC 依赖闭包 |
| `Aurora.PipelineTest` / `Aurora.Pipeline.GpuTest` (`gpu`) | 共享声明布局、Pass 资源绑定、Scene/CSM/Clustered/Hi-Z/GTAO/SSR/Bloom/GI/TSAA 管线（其中 `ShaderTargets/*` 拆为 6 个 CTest 分片 `Aurora.PipelineTest.ShaderTargets.0..5`） |
| `Aurora.AdaptorTest` | 材质/World/资产对接 |
| `Aurora.CookTest` | 离线网格/材质/纹理烘焙与程序化几何 |
| `Aurora.EditorMcpTest` | Aurora 编辑器 MCP 提供方 |
| `Aurora.Renderer.*Test` / `Aurora.Renderer.GpuSubmissionTest` (`gpu`) | FrameGraph 契约/Prepare/Coordinator/Resource 与原生 GPU 提交 |

规范与验收见 `openspec/specs/aurora-renderer/spec.md`、`openspec/changes/refactor-aurora-target-shader-artifacts/tasks.md` 及归档 `openspec/changes/archive/2026-12-19-refactor-aurora-shader-source-techniques/tasks.md`。
Windows MSL 编译/反射不代表原生 Metal 验收。独立 Core-only 产品消费者不链接 Slang；
原生测试 exe 为其它用例仍链接 compiler；无源/无编译器验收使用独立 stripped host，并按日期及平台记录。
普通 2D 材质纹理/sampler 与骨骼 palette 已接入；不据此宣称支持全部变形、完整 PBR 或通用 PSO 系统。


变体补充（2026-10-25）：Core 统一归一化 Vertex / Pipeline / Shader 三域；Material、Batch、fullscreen、compute 是 S 的不同提供者。
业务 API 只传 bool/int32/uint32 Key/Value，JSON 关联 source symbol；compile/native lowering 与 native ID 由对应 target 的源码声明反射决定。
完整选择、stage code、executable 身份分离，native ID 按 stage 独立；产品必须显式发布完整选择。Group 2 零或一个 cbuffer，已知 inactive 值保留并验证类型。
Scene Prepare 在 graph 声明前完成附加程序准备；Scene Pipeline 的四个 SHADOWS/IBL 请求是显式策略，不自动遍历所有选项组合。
