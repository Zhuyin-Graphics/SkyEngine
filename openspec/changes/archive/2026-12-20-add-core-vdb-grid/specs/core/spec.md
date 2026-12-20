## ADDED Requirements

### Requirement: Core 通用稀疏体素存储

Core SHALL 提供以三个 int32 坐标索引的类型化稀疏体素容器，支持 background、常量 tile 和连续叶体素。容器 SHALL 归现有 Core target，不依赖 Framework、Aurora、RHI、业务 plugin 或 OpenVDB。非模板实现 SHALL 由 Core 唯一编译，测试 SHALL 链接 Core。首版 SHALL 使用独立实例所有权，不注册全局服务或反射 metadata，不隐式复制或移动树。

#### Scenario: 空树和离散体素
- **WHEN** 消费方创建 background 为 3 的树并写入互不相邻的两个坐标
- **THEN** 两点读取返回所写内容，其余坐标返回 3 且 inactive，读取不分配节点

#### Scenario: 独立构建
- **WHEN** 仅构建 Core 与 CoreTest 并调用稀疏体素 API
- **THEN** 不引入 renderer、World 或第三方 VDB 的编译、链接和装载依赖

### Requirement: 体素值与 active 状态正交

容器 SHALL 独立保存数值和 active 状态；inactive SHALL NOT 隐含 background、零或无数据。SetVoxel SHALL 显式指定两者；SetActive SHALL 保留值；ResetVoxel SHALL 恢复 background/inactive。background SHALL 在实例生命周期内固定，Clear SHALL 保留 background。

#### Scenario: active 零值与 inactive 非零值
- **WHEN** background 为 0，在 A 写入 `{0, true}`，在 B 写入 `{-5, false}`
- **THEN** A 参与 active 访问，B 读取仍为 -5 且不参与 active 访问，B 的值不能被忽略或当作 background

#### Scenario: 关闭状态与重置的区别
- **WHEN** 在一个值为 7 的 active 体素执行 SetActive(false)，随后执行 ResetVoxel
- **THEN** 前一步返回 `{7, false}`，后一步返回 `{background, false}`

### Requirement: 体素块分裂与无损剪枝

范围填充 SHALL 对完整覆盖的树域保存常量 tile，并仅对部分覆盖的域下降。tile 分裂 SHALL 让全部新子域继承原 value/active，再覆盖目标部分。Prune SHALL 仅在 value 可无损合并且 active 一致时折叠，SHALL NOT 以 epsilon 隐式损失精度。root 项仅在其为 background/inactive 常量时可移除；浮点合并 SHALL 保留 signed zero 与 NaN 位表示。

#### Scenario: 修改常量块中的一点
- **WHEN** 一个区域填充为 `{4, true}`，随后只把其中一点改为 `{8, false}`
- **THEN** 该点变更，其余坐标仍为 `{4, true}`，Prune 不改变任何坐标的读取结果

#### Scenario: inactive SDF 内部
- **WHEN** 一个常量区域值为负且 inactive，而 background 为正
- **THEN** 剪枝可合并其拓扑但必须保留该负值区域，不能删除为 background

#### Scenario: 不同 active 或浮点表示
- **WHEN** 节点含相同数值但不同 active，或含不同 signed-zero/NaN 位表示
- **THEN** Prune 不以一次常量替换丢失这些差异

### Requirement: 稀疏体素坐标与显式失败

坐标分解 SHALL 对负数使用 floor 语义并保留三个 int32 的完整身份。范围 SHALL 使用可表达 `INT32_MAX + 1` 的 int64 半开边界，空范围为成功 no-op，逆序或越域范围返回显式错误。字节大小、节点预算、偏移和计数 SHALL 检查溢出；编辑 SHALL 在发现显式校验失败前不发布修改。标准库分配异常不属于转换为 Status 的承诺；新增实现 SHALL NOT 使用 throw 或 try/catch。

#### Scenario: 负坐标跨叶边界
- **WHEN** 访问 x 为 -9、-8、-1、0、7、8 的体素，叶边长为 8
- **THEN** leaf origin 分别为 -16、-8、-8、0、0、8，所有 local 坐标处于 0 到 7

#### Scenario: 最大坐标及非法范围
- **WHEN** 填充 `[INT32_MAX, INT32_MAX + 1)` 的单体素范围，再提交逆序或越域范围
- **THEN** 前者成功写入最后合法坐标，后者返回错误且已存在内容保持不变

#### Scenario: 编辑预算不足
- **WHEN** 一次填充所需新增节点超过显式配置的增长上限
- **THEN** 返回 LimitExceeded 且整次填充不修改原树，不以部分填充表示成功

### Requirement: 稀疏区域遍历与统计

容器 SHALL 提供有限存储区域遍历与 active 区域遍历，常量 tile SHALL 作为区域访问而非强制展开。存储遍历 SHALL 包含 inactive 非背景数据；active bounds SHALL 包含 active tile 的完整覆盖域；active 体素计数 SHALL 包含 tile 体积并检测 uint64 溢出。空 active bounds 与计数失败 SHALL 保留调用方输出。遍历回调 SHALL 为只读，调用方不得在回调中修改树。

#### Scenario: 整块 active tile
- **WHEN** 8x8x8 区域为单个 active tile
- **THEN** 区域访问不要求 512 次回调，active 计数为 512，bounds 覆盖全部 512 个体素

#### Scenario: 无 active 或计数溢出
- **WHEN** 查询空 active 树的 bounds，或执行超出 uint64 的计数计算
- **THEN** 分别返回无 bounds 或 Overflow，已有输出均不被覆盖

### Requirement: 体素读取缓存与并发所有权

树的任意写入 SHALL 独占；无写入期间允许并行只读。accessor SHALL 非拥有且每线程独立，tree 生命周期 SHALL 覆盖 accessor。每次成功修改 SHALL 推进不回绕的 revision；accessor SHALL 在解引用缓存节点前检查 revision，变化时重新定位。revision SHALL NOT 被视为并发同步原语，耗尽 SHALL 在写入前返回显式错误。首版 SHALL NOT 暴露不受约束的 leaf 可写指针。

#### Scenario: 读缓存后剪枝
- **WHEN** 同一线程通过 accessor 缓存一个 leaf，随后完成会删除该 leaf 的剪枝，再通过 accessor 读取
- **THEN** accessor 丢弃旧缓存并返回新树值，不解引用已释放节点

#### Scenario: 多线程只读
- **WHEN** 没有并发写入，两个线程分别持有自己的 accessor 读取同一棵存活树
- **THEN** 结果与普通 Read 一致，不在树中懒创建缓存或节点

### Requirement: 无指针体素快照与受检视图

Core SHALL 提供独立拥有、不可变、显式编码的 VDB 快照以及非拥有 CPU 参考 view。快照 SHALL 使用版本化自有格式，不宣称为 `.vdb` 或 `.nvdb`。格式 SHALL 声明 value type、topology profile、字节序、offset/count、布局与索引规则，不存进程指针、STL 内存表示或隐式 C++ padding。v1 SHALL 明确编码 float32/int32/uint32/float32x3，使用 little-endian 与 32-bit offset/index，总长小于 4 GiB；超限或不支持类型返回错误。

root 项 SHALL 按完整有符号坐标排序，node/leaf SHALL 按固定顺序输出；padding 和无语义字段 SHALL 确定性写零。所有版本、profile、类型、长度、section、索引、mask、保留字段和算术边界 SHALL 经验证后才生成 view。外部枚举 SHALL 在转型前检查独立 END 边界，END 本身无效。BuildSnapshot 与 ValidateSnapshot 失败 SHALL 保留原输出。

#### Scenario: 快照独立于可编辑树
- **WHEN** 构建快照后继续修改或销毁原树
- **THEN** 快照与其存活 view 仍返回构建时的值和 active，view 生命周期不得超过快照拥有者

#### Scenario: 确定性与类型编码
- **WHEN** 同一规范化树多次生成快照，包含 float32x3 或 active 零值
- **THEN** 字节一致，三个浮点分量以显式 12-byte stride 编码，CPU view 保留 value 与 active

#### Scenario: 非法快照和未知类型
- **WHEN** 输入含截断 section、溢出 offset/count、重复 root、错误 child index、未知版本/type/profile 或枚举 END
- **THEN** 返回明确失败，不产生可供读取的无效 view，也不覆盖已有有效输出

### Requirement: 体素快照与 GPU 资源边界

Core SHALL 仅提供 CPU 数据、布局和参考读取，不创建 device、GPU buffer、队列或 fence。GPU 消费方 SHALL 使用已验证快照，并独立检查设备 buffer 大小与 shader 能力。快照资源 SHALL 保留到全部 GPU 读取完成，新旧版本切换不得提前回收在途数据。实际 GPU 支持 SHALL 以目标平台 shader 编译和 CPU/GPU value/active 对比为验收依据；仅有无指针布局或 CPU round-trip SHALL NOT 被描述为 GPU 已验收。

#### Scenario: GPU 集成尚未实现
- **WHEN** CoreTest 通过快照 round-trip，而消费方 shader 尚未编译执行
- **THEN** 状态记为 Core 快照通过、GPU 集成待验收，不声明某个图形后端已支持

#### Scenario: 在途快照被替换
- **WHEN** GPU 仍在读旧版本，而消费方准备好新版本
- **THEN** 消费方在新版本可用后发布它，并保持旧资源直到对应 GPU 完成条件满足
