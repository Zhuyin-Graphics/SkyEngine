状态：Core CPU 容器、v1 快照、校验器、CPU 参考 view、单元测试与 Release 基准已完成验证；GPU shader/设备集成及 OpenVDB/NanoVDB converter 属于后续范围，不因本清单完成而宣称已支持。

## 1. 基础类型与拓扑

- [x] 1.1 在现有 Core 内实现 VdbCoord、int64 半开 VdbIndexBox、VdbStatus 与受检寻址；覆盖负坐标、int32 极值、空/逆序/越域范围和 END 拒绝。
- [x] 1.2 实现单 owner 的 root/tile/internal/leaf 与 VdbValueTraits，确认 float signed-zero/NaN 的无损判断；不新增 target 或三方依赖。
- [x] 1.3 实现 background 读取与 SetVoxel，验证 tile 拆分继承、隔离坐标和读取无分配。

## 2. 编辑、遍历与生命周期

- [x] 2.1 实现 SetActive、ResetVoxel、Clear 和独占修改 revision，验证保留值、旧缓存失效与 revision 耗尽拒绝。
- [x] 2.2 实现按层级 Fill 与节点增长预算预检，验证完整覆盖保持 tile、局部修改不影响邻域以及显式失败不产生部分填充。
- [x] 2.3 实现无损 Prune，验证不同 active、inactive 非背景、signed zero/NaN 以及恢复 background 的回收。
- [x] 2.4 实现只读区域遍历、active bounds 和受检体素计数；覆盖 active tile、空结果及算术溢出 helper。
- [x] 2.5 实现独立 ReadAccessor，验证写入/剪枝后的重新定位及多个线程独立 accessor 的只读一致性。
- [x] 2.6 用固定种子的混合操作序列与稠密参考模型对照，覆盖 Set/Fill/Reset/Prune、正负叶边界和内部节点边界。

## 3. 快照与 CPU 参考 reader

- [x] 3.1 固化 v1 字段表、topology profile、类型 ID、offset/index、section 对齐、value stride 与保留字段；未知标记显式拒绝。
- [x] 3.2 实现显式字段编码和确定性遍历，支持 float32/int32/uint32/float32x3，输出独立 owner 且失败不覆盖旧快照。
- [x] 3.3 实现完整 buffer validator 与 CPU view，覆盖截断、越界/溢出、错误排序/重复 key、重叠 section、非法索引/mask/版本/type/profile。
- [x] 3.4 以 byte fixtures 和 round-trip 验证所有类型、active 零值、inactive 非背景、负坐标与叶/根边界；确认销毁原树后快照仍可读。
- [x] 3.5 提供未来 shader 可复用的格式说明和查询期望数据，明确 GPU 接入需实际编译和回读验收，当前不记为完成。

## 4. 工作负载与构建验收

- [x] 4.1 对孤立点、窄带 SDF、簇状密度和大均匀域记录 root/internal/leaf 数、实际内存、读写/Fill/Prune/快照时间与峰值内存；基于结果复核紧凑拓扑。
- [x] 4.2 关闭 SandboxEditor，使用现有 cmake-build-debug cache 重新配置并构建真实 Core/CoreTest，不替换 generator 或 3RD_PATH。
- [x] 4.3 运行 CoreTest 的 VDB 用例及完整 CoreTest；运行 `python python/tests/test_cmake_source_ownership.py`，确认生产源码唯一 owner。
- [x] 4.4 检查变更源码的 ASCII/include/注释/类型转换/异常规则，记录实际测试与基准结果，不把未来 GPU 或互操作能力记为已交付。

## 5. 设计与交付核对

- [x] 5.1 用实现事实更新设计、delta 与任务状态，运行 `openspec validate add-core-vdb-grid --strict`；仅本 change 作为实现/验收 owner。
- [x] 5.2 交付时列明 Core 已验证能力、GPU/互操作剩余范围及性能局限；若用户要求提交或 archive，先展示对应材料并取得明确确认。
