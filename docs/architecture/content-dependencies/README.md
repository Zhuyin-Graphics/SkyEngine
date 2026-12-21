# SkyEngine 模块与 plugins 依赖图

`dependencies.json` 是经过源码核对的绘图快照（当前更新至 2026-12-21，包含 `engine/mcp`、`engine/script`、`engine/network/{core,adaptor}`、`engine/weather/{builder,editor}`、统一后的单插件 `plugins/network`、`Terrain.Adaptor`/`Vegetation.Adaptor`、`plugins/mcp` 与 `plugins/usd` 导出插件，已移除已删除的 `Weather.Particle` 与拆分前的 `network-{enet,asio,gns}`）；`render.py` 使用 Pillow 确定性导出 `skyengine-dependencies.png`（若环境缺少 Pillow 或 CJK 字体，需在具备依赖的环境重新生成 PNG）。

```powershell
python docs/architecture/content-dependencies/render.py
```

默认使用 Windows 微软雅黑，依赖 Pillow；其他环境可传入 `--font`、`--bold-font` 指定支持中文的字体。`--scale` 控制分辨率，默认 1.5。

- 实线箭头：直接编译 / 链接依赖；虚线箭头：显式模块装载依赖。
- 箭头指向被依赖方。每条泳道重复绘制被依赖目标，同名引用表示同一 target。
- 同一源框合并静态实现与模块入口，也可合并紧密相关的 target；出边是组内直接对外依赖的并集。组内链接省略，斜线分隔的引用框同理。
- 数据取自对应 `CMakeLists.txt`、`plugins/plugins.json`、`configs/modules_editor.json`、`configs/modules_game.json`、`configs/modules_asset_tool.json` 和编辑器 fallback。该快照不是 CMake 解析器，架构调整时需同步核对数据。
- 包含 plugin 清单全部 12 项，以及 Core、Framework、Content、Animation、Aurora、Sandbox 和关联 Audio、Particle、Weather、Network、Script 子系统。
- 不展开三方库、测试、生成工具、平台附加依赖与组内静态链接；不把构建/部署顺序误画成链接关系。显示完整仓库能力而非当前配置的启用集合。
- Terrain/Vegetation 已通过各自独立静态库 `Terrain.Adaptor` / `Vegetation.Adaptor` 链接 `Aurora.Core.Static` 接入 Aurora 渲染，`TerrainBuilder` 仍复用含 World 实现的 `Terrain.Static`。Jolt/Recast 的持久 metadata 当前仍归 runtime 入口。

生产代码与图源分离；生成图片不会改变构建配置。
