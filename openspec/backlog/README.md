# 未展开草案

未形成完整 delta / 验收计划的规划草案保留在此目录，不列入 `openspec list` 的当前变更。当前接受的契约从 [领域索引](../README.md) 进入。

当前无待展开草案（历史草案 `animation-events`、`audio-world-integration`、`aurora-cook-schema-layering` 与 `audio-animation-bridge` 均已由主线实现替代/交付并移除；其中动画事件驱动音频/粒子播放已由 `WorldSignal` + `AudioCueBankComponent` + `ParticleCueComponent` 在 `world`/`animation`/`audio`/`particle` 主规范中落地）。

后续如有暂不排期的草案可放回本目录；重新排期时将其移回 `changes/`，补齐 design、canonical 领域 delta 与验收任务，再运行 `openspec validate --all --strict`。
