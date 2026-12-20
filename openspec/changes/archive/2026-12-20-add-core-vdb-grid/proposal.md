状态：Core CPU 容器、v1 快照格式、校验器、CPU 参考 view、单元测试与 Release 基准已完成验收；GPU shader/设备回读与 OpenVDB/NanoVDB converter 属于后续消费方范围，不宣称已交付。

## Why

Core 缺少可供 SDF、密度、占据场和其它数值场复用的通用稀疏体素容器。需要同时定义可编辑 CPU 数据与适合 GPU 读取的快照边界，避免业务系统各自实现体素存储，或把渲染和 OpenVDB 工具链依赖引入 Core。

## What Changes

- 在现有 Core target 内设计 `sky::VdbTree<T>`：有符号整数坐标、background、独立 active 状态、常量 tile、稠密叶块、局部写入、范围填充、无损剪枝与区域遍历。
- 首版推荐紧凑拓扑 `Root -> Internal(8^3 slots) -> Leaf(8^3 voxels)`，每个根项覆盖 `64^3` 体素。明确它是 VDB 风格的自有结构，而非 OpenVDB/NanoVDB 布局；保留基于实测调整拓扑的设计空间。
- 设计独立的不可变 `VdbSnapshot` 与只读 CPU view：连续数据、显式编码、无指针、确定性根项排序、受检 offset/index，为后续 GPU reader 提供契约。首版 GPU 可编码值限定为 float32 / int32 / uint32 / float32x3，CPU 模板不受该清单限制。
- 明确读取缓存、所有权、并发、负坐标、计数溢出、错误返回及快照发布语义。Core 仅处理 index space；世界变换与业务语义由消费方持有。
- 给出 OpenVDB 语义兼容、文件转换、NanoVDB 输出、原生布局兼容四层成本；首版保留转换所需的值和状态，不引入 `.vdb` codec 或完整 OpenVDB。

## Capabilities

### New Capabilities

无新增领域。稀疏体素数据结构属于现有 `core`。

### Modified Capabilities

- `core`：新增通用稀疏体素容器、可移植只读快照与生命周期契约。

## Impact

- 预期代码位置：`engine/core/include/core/volume`、`engine/core/src/volume`、`engine/core/test/Vdb*Test.cpp`。复用现有 `Core` / `CoreTest`，不新增 target、模块入口或 plugin，不迁移现有 OctTree/Bvh。
- 不增加 Framework、Aurora、RHI、OpenVDB、TBB 或 CUDA 依赖；非模板生产源码由 Core 唯一编译，测试链接 Core。
- GPU shader、设备上传与退休由后续消费方集成承接；本 change 的代码范围止于 CPU 容器与可移植快照。实际 GPU reader 必须以 CPU/GPU 一致性实测单独验收。
- OpenVDB 导入导出、NanoVDB 互转、资产 metadata、世界变换、采样算法、ray marching、GPU 写入与流式分页不作为首版交付承诺。后续 converter 应在有实际消费方时明确归属，不能先创建无业务 owner 的 plugin 或将第三方异常捕获塞入 Core。
- 当前代码与测试已进入 `Core` / `CoreTest` 并完成本地验收；按 AGENTS.md 规则，等待用户明确确认后再执行 archive 与 git commit。
