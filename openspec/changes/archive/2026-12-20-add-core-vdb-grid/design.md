## Context

用户要求通用稀疏体素容器归 Core，同时考虑 GPU 读取，并评估 OpenVDB 等互操作成本。Core CPU 容器、v1 快照格式、校验器、CPU 参考 view、单元测试与 Release 基准已完成验证；GPU shader 编译/设备回读验收以及 OpenVDB/NanoVDB converter 仍属后续消费方范围。

仓库现状：

- `engine/core/include/core/tree/OctTree.h` 存储带 bounds 的对象，不提供 background、tile 或逐体素 active 语义；不将它改造成体素树。
- `engine/core/CMakeLists.txt` 的 Core 是既有静态库；`CoreTest` 已链接 Core。新代码延续这些 owner。
- `ArrayBit` 的存储数包含额外 word，且未提供所需的限定长度遍历；首版直接使用 `std::bitset<512>`，不扩张为全局 bitset 重构。
- 现有 `ObjectPool` 不负责析构所有未归还对象，不直接承担树节点生命周期。首版使用唯一所有权节点；是否增加池化由测量决定。
- `sky::Result<T>` 目前只是 bool/value pair；VDB 使用局部具名 `VdbStatus` 表达错误，不改造整个 Core 的错误类型。

## Goals / Non-Goals

**Goals:**

- CPU 可编辑的稀疏整数格点容器，支持标量、向量和满足约束的自定义数据。
- 清楚地区分缺省 background、常量 tile、leaf voxel，以及独立于数值的 active 状态。
- 提供无指针的不可变快照与 CPU 参考 reader，使未来 GPU reader 有可验证的数据契约。
- 保留常见 OpenVDB 数值场的值、active、background 信息，允许后续无重采样转换。

**Non-Goals:**

- 首版不实现 `.vdb` / `.nvdb` 文件 IO、完整 OpenVDB API/算法兼容、points/attributes、流式分页、GPU 动态拓扑或任意世界变换。
- 本 change 不改 Aurora 模块、target 或装载入口，不实现具体渲染 feature。GPU shader 与设备资源集成在实际消费方出现后独立验收。
- Core 不推断某个值是距离、密度、材质或速度；active 也不自动解释为非零、实体内部或可见区域。

## Decisions

### 1. 可编辑树与只读快照分离

```mermaid
flowchart LR
    A[CPU consumer] --> B[VdbTree T in Core]
    B -->|BuildSnapshot| C[Immutable packed snapshot]
    C --> D[CPU reference view]
    C --> E[Future GPU upload and reader]
    B -. value and region visitor .-> F[Optional OpenVDB or NanoVDB converter]
```

`VdbTree<T>` 以 CPU 插入、修改和剪枝为目标；`VdbSnapshot` 是独立拥有字节数据的不可变产物。BuildSnapshot 在新对象中构建，验证成功后才替换调用方输出。两者不共享节点地址，不要求 CPU 树采用 GPU ABI。

这是本方案建议，不是 OpenVDB 的兼容承诺。NanoVDB 可作为未来另一种 snapshot 输出；不在 Core 公共 API 中暴露它的类型。

### 2. 首版采用紧凑 VDB 风格拓扑

```text
Root: hash map keyed by signed block coordinate
  entry = uniform Tile<T> or owned InternalNode<T>
  each entry covers 64 x 64 x 64 voxels

InternalNode: 8 x 8 x 8 slots
  slot = uniform Tile<T> or owned LeafNode<T>
  each slot covers 8 x 8 x 8 voxels

LeafNode: 8 x 8 x 8 values + 512 active bits
```

- root 缺项表示 `{background, inactive}`。所有 internal 槽位都具有定义良好的 tile 或 child 状态。
- internal 采用 `childMask` 与 `tileActiveMask`；child 位为 1 时对应 tileActive 位固定为 0，不解释无效的 tile payload。
- leaf 为连续 512 项；固定线性顺序 `x + 8 * (y + 8 * z)`。这是自有顺序，转换器必须显式映射外部布局。
- 首版节点字段保持类型安全：分别存储 child 唯一所有权和 tile values，不做指针/数值 type punning。节点私有，不向调用方提供可长期持有的可写引用。
- Tree 为显式对象，不使用全局 registry、singleton 或 metadata 注册；首版禁用隐式复制和移动，避免隐藏深拷贝及 accessor owner 迁移。

按 float32 估算，leaf 数值 2,048 B，active mask 64 B，另有节点头与对齐。在 64-bit pointer、独立 child/value 数组模型下，internal 核心数组约 6,272 B；一次孤立新根路径约 8,384 B 加上节点头与 root 开销。这是布局预算，不是实际 sizeof 或性能数据。

OpenVDB 常见拓扑为 `Root -> 32^3 -> 16^3 -> 8^3`，单根域 `4096^3`。[官方结构说明](https://www.openvdb.org/documentation/doxygen/overview.html)

选择紧凑拓扑的理由是控制小型稀疏容器首次分配成本。代价是大体积场的 root 项更多：整块 `4096^3` 常量域需要 `64^3 = 262,144` 个紧凑 root tile，而标准拓扑可用一个同范围 root tile。首版选择必须用孤立点、窄带 SDF、簇状密度及大均匀域四类数据复核；若真实场景以大均匀域为主，应在冻结 v1 ABI 前改用额外 internal 层或标准分支配置，不承诺当前配置最优。

暂不公开任意层数的模板元编程接口。snapshot 记录拓扑 profile，reader 对未知 profile 明确拒绝；未来增配不是默默重解释旧数据。

### 3. 值与 active 完全正交

| 状态 | 读取结果 | active |
| --- | --- | --- |
| root 缺项 | background | false |
| 常量 tile | tile value | tile active |
| leaf voxel | stored value | active mask |

- `SetVoxel(coord, value, active)` 同时明确写两者，不提供隐藏激活的 `operator[]`。
- `SetActive(coord, active)` 只修改状态，保留值。将 background 点设为 active 仍需创建相应存储。
- `ResetVoxel(coord)` 恢复 `{background, false}`。关闭 active 不等于 Reset，非 background 的 inactive 值必须保留。
- 拆分 tile 时，全部新子项继承原 value 和 active，再覆盖目标子域。不得把邻近区域重置为 background。
- `Prune()` 仅在所有子项数值可无损合并且 active 一致时折叠；只有与 background 等价且 inactive 的 root tile 才能被移除。
- background 在 Tree 创建后固定；`Clear()` 保留 background。修改 background 的全局语义留待明确需要时设计。

CPU 的 T 要求可默认构造、可复制、平凡析构，并具备无副作用的 `VdbValueTraits<T>::EqualForPrune`。通用 traits 不对含 padding 对象做 memcmp。内置浮点 traits 按分量位表示判断，以保留 signed zero 和 NaN payload；本版不做 epsilon 剪枝或隐式有损转换。

### 4. 坐标、范围与数值边界

- `VdbCoord` 为三个 int32。完整 key 保留三轴，不用存在截断风险的 21-bit-per-axis Morton key 代替坐标身份。
- 节点分解采用数学 floor division，余数在 `[0, side)`。例如 `-1` 的 leaf origin 为 `-8`、local 为 `7`；不依赖有符号右移、左移负数或先转小整数的行为。
- `VdbIndexBox` 使用 int64 的半开边界 `[min, maxExclusive)`，端点允许至 `INT32_MAX + 1`，从而表达最后一个合法体素。先检查范围和顺序；空区间为成功 no-op，反向或越域区间失败。
- 点加邻域偏移、边界乘法、字节长度和体素计数均使用受检宽整数运算。全部 int32 三维空间的体素数超过 uint64，`TryGetActiveVoxelCount` 必须能返回 Overflow，不能声称 uint64 总能覆盖。
- 范围填充按层级交叠进行；完整覆盖的 node 直接替换成 tile，只在部分覆盖时下降。可设置每次编辑的节点增长上限，预检所需节点后返回 LimitExceeded，避免巨大合法范围变成无界工作。
- 业务校验失败保留原树/输出。显式失败与分配异常分开：遵守仓库规则，不主动 throw、不加 try/catch，也不承诺能把标准库 OOM 转换成 Status。

### 5. 建议 API 与文件归属

以下为接口草案；实现时遵循仓库命名与 include 规范。

```cpp
struct VdbCoord;
struct VdbIndexBox;
enum class VdbStatus : uint8_t;
template <typename T> struct VdbSample;
template <typename T> class VdbTree;
template <typename T> class VdbReadAccessor;
class VdbSnapshot;
template <typename T> class VdbSnapshotView;
```

| API | 契约 |
| --- | --- |
| `Read(coord) -> VdbSample<T>` | 按值返回 value 与 active；缺项不是错误；不分配 |
| `SetVoxel / SetActive / ResetVoxel -> VdbStatus` | 显式编辑语义；校验失败不修改 |
| `Fill(box, value, active) -> VdbStatus` | 分层覆盖、预检范围及增长限制 |
| `Prune() -> VdbStatus` | 无损折叠，保留所有坐标上的值和 active |
| `VisitStoredRegions(visitor)` | 枚举有限存储的 tile 区域与 leaf voxel，包含 inactive 非背景值；不展开隐式 background |
| `VisitActiveRegions(visitor)` | tile 为一个区域回调，不强制展开成体素；只读回调不得修改树 |
| `TryGetActiveVoxelCount(out) -> VdbStatus` | 计入 active tile 覆盖体积，溢出不覆盖 out |
| `TryGetActiveBounds(out) -> bool` | 无 active 时 false 且保持 out；包含 tile 的整个覆盖域 |
| `BuildSnapshot(tree, out) -> VdbStatus` | 支持的显式编码类型、确定性输出、失败保持 out |
| `ValidateSnapshot(bytes, outView) -> VdbStatus` | 完整校验后产生非拥有只读 view；失败保持 outView |

错误码使用独立 `END` 边界；至少区分 InvalidRange、LimitExceeded、Overflow、UnsupportedType、UnsupportedFormat、InvalidBuffer 与 RevisionExhausted。外部值先检验后转型，END 不作为合法值。

```text
engine/core/include/core/volume/
  VdbTypes.h             coordinates, boxes, status, samples
  VdbTree.h              editable tree and template implementation
  VdbReadAccessor.h      optional read locality cache
  VdbSnapshot.h          owner, view and explicit value codecs
engine/core/src/volume/
  VdbTypes.cpp           non-template checked arithmetic
  VdbSnapshot.cpp        non-template layout validation
engine/core/test/
  VdbTreeTest.cpp
  VdbSnapshotTest.cpp
```

模板 node/helper 放 `sky::detail` 或随模板实现的 detail 文件；不把内部字段当稳定 API。非模板实现只由 Core 编译，CoreTest 只编测试文件。没有初始化服务或模块入口。

### 6. 快照格式与 GPU 读取边界

快照 v1 为自有二进制格式（magic `0x56444253` / ASCII `"SBDV"`，version `1`，little-endian，16-byte section 对齐，总长 `< 4 GiB`），不冒用 `.vdb` / `.nvdb` 扩展名。序列化通过 `VdbWriteU32LE` / `VdbWriteI32LE` 逐字段编码，不 memcpy C++ struct 或 `std::bitset`。

**Frozen v1 Header（固定 80 bytes，offset 0）：**

| Offset | Field | Type | Rule |
| ---: | :--- | :--- | :--- |
| `0` | `magic` | `uint32` | `0x56444253u` (`"SBDV"`) |
| `4` | `version` | `uint32` | `1u` |
| `8` | `topologyProfile` | `uint32` | `0u` (`VdbTopologyProfile::Compact64`), `< END (1)` |
| `12` | `valueType` | `uint32` | `0=Float32, 1=Int32, 2=Uint32, 3=Float32x3`, `< END (4)` |
| `16` | `valueStride` | `uint32` | `4`（标量）或 `12`（`Float32x3`） |
| `20` | `flags` | `uint32` | 保留，v1 必须为 `0` |
| `24` | `totalSize` | `uint32` | 必须等于输入字节总长（`>= 80`，`< 4 GiB`） |
| `28` | `reserved0` | `uint32` | 必须为 `0` |
| `32..39` | `rootSectionOffset`, `rootCount` | `uint32[2]` | count=0 时 offset 必须为 0；否则 `>= 80` 且 16 B 对齐 |
| `40..47` | `internalSectionOffset`, `internalCount` | `uint32[2]` | 同上 |
| `48..55` | `leafSectionOffset`, `leafCount` | `uint32[2]` | 同上 |
| `56..67` | `backgroundRaw[3]` | `uint32[3]` | background 原始 little-endian words；标量类型末尾 2 个 word 必须为 `0` |
| `68..79` | `reserved1[3]` | `uint32[3]` | 全部必须为 `0` |

**Frozen v1 Section Record 布局：**

| Section | 单项字节数 | 字段布局（全部 little-endian `uint32` / `int32`） |
| :--- | :---: | :--- |
| Root table | `32 B` | `[0..11] int32 block(x,y,z)`（严格按有符号字典序升序，范围 `[-33554432, 33554431]`）；`[12..15] flags`（bit0=`isChild`, bit1=`tileActive`, 互斥）；`[16..19] childIndex`（`isChild=1` 时 `< internalCount`，否则 `0`）；`[20..31] tileValue[3]`（`isChild=1` 时全 `0`） |
| Internal section | `4224 B` (4 B)<br>`8320 B` (12 B) | `[0..63] uint32 childMask[16]`；`[64..127] uint32 tileActiveMask[16]`（与 `childMask` 逐位互斥）；`[128..2175] uint32 childIndices[512]`（child 槽位 `< leafCount`，tile 槽位 `0`）；`[2176..] tileValues[512 * valueStride]`（child 槽位字节全 `0`） |
| Leaf section | `2112 B` (4 B)<br>`6208 B` (12 B) | `[0..63] uint32 activeMask[16]`（线性序 `lx + 8 * (ly + 8 * lz)`）；`[64..] values[512 * valueStride]` |

**未来 Shader 参考查询路径（与 `VdbSnapshotView<T>::Read` 一致）：**
1. 对 `(x, y, z)` 执行数学 floor 除法分解为 `rootBlock = floor(coord / 64)`、`internalSlot = ix + 8*(iy + 8*iz)`、`leafVoxel = lx + 8*(ly + 8*lz)`。
2. 在 `[rootSectionOffset, rootCount)` 按有符号 `(blockX, blockY, blockZ)` 二分查找 `rootBlock`；未命中返回 `{backgroundRaw, false}`。
3. 命中 root 时检查 `flags & 1`：为 `0` 返回 `{tileValue, (flags & 2) != 0}`；为 `1` 读取 `internalIndex` 并定位 `internalBase`。
4. 测试 `childMask` 对应位：为 `0` 返回 `{tileValues[slot], tileActiveMask[slot]}`；为 `1` 读取 `childIndices[slot]` 定位 `leafBase` 并返回 `{values[leafVoxel], activeMask[leafVoxel]}`。
5. Golden 查询参考向量见 `VdbSnapshotTest.ShaderReferenceQueryFixtureVectors`（覆盖负坐标 root tile、internal tile、active `+0.0f` / `-0.0f`、inactive 非背景叶体素与 background miss）。**注**：当前仅完成 CPU round-trip 与 validator 验收，尚未在任何图形后端编译执行 GPU shader，不宣称 GPU 已支持。

- v1 使用 little-endian、32-bit section offset/index 与显式字段宽度；buffer 总长必须小于 4 GiB，超限返回 `LimitExceeded`。GPU upload 的设备上限可能更小，由消费方检查；不能把格式上限当作设备保证。
- section 起点按 16 B 对齐，float32x3 按三个 32-bit 分量编码为 12 B value stride，通过 raw buffer 分量加载；不得依赖 C++ Vector3、HLSL float3 或 Metal struct 的布局一致。
- 类型为明确白名单 float32/int32/uint32/float32x3，类型 ID 与 `END` 独立；未知类型/版本/profile 被拒绝。CPU 其它 T 的合法存在不意味着能导出 GPU buffer。
- root 查询先使用排序表二分，内部与叶层直接索引；复杂度为 `O(log(rootCount))` 加固定层访问。与 CPU hash root 的期望 O(1) 不混称。GPU root hash、批量查询或缓存仅在 profile 数据表明必要时加入。
- root 和 child 按固定坐标/slot 顺序输出，padding 与非语义 payload 写零。对相同规范化树输出相同字节；若两棵树拓扑不同但读值相同，调用方先显式 Prune 才能比较规范化结果。
- validator 检查长度、offset/count 乘加溢出、section 重叠/对齐、间缝与尾部零字节、root 坐标域与严格升序去重、internal/leaf 1:1 唯一引用、mask 互斥及保留字段。GPU 只消费已经验证的 buffer。
- CPU reference view 使用与 shader 一样的字段定义；未来 reader 以批量坐标回读比较 value 位表示与 active，覆盖负坐标、所有层边界、inactive 非背景 tile。只通过 CPU round-trip 不能宣称 GPU 可用。

快照拥有者生命周期覆盖所有 view。GPU 上传、资源绑定、队列同步及 fence 退休由消费方持有；新快照完成并成功提交后才切换版本，旧 buffer 保留到最后一次 GPU 使用完成。首版每次完整重建快照，不承诺增量更新；变化频繁时构建开销、CPU 双份内存和传输量必须实测。

### 7. 并发与 accessor

树无并发写保证；写入、Fill、Prune 和 Clear 必须独占。无写入期间允许多个线程只读，但每线程独立 accessor，不能共享其可变缓存。

ReadAccessor 非拥有，tree 必须比它长寿。每个成功修改推进 uint64 revision；读取先比较 revision，再使用缓存指针，变化时清缓存。计数不回绕，耗尽在修改前返回显式错误。revision 不是同步原语，不允许一边写树一边读取缓存。

首版不提供 leaf 裸可写指针或“多线程改不同体素就安全”的承诺：active mask word、节点统计以及拓扑修改可能共享。不可变快照允许并发读取；发布和回收由上层拥有者同步。

### 8. OpenVDB / NanoVDB 兼容范围和成本

以下低/中/高是相对工程成本估计，尚无实施或基准支撑；不等同排期。

| 路线 | 初次成本 | 持续成本 | 本方案位置 |
| --- | --- | --- | --- |
| 保留 value / active / background / tile 语义 | 低 | 边界回归测试 | 首版直接采用 |
| 常见数值 `.vdb` 离线导入/导出 | 中 | 文件版本、codec、类型与 transform 测试矩阵 | 可选 converter，Core 无依赖 |
| OpenVDB 常见静态资产直接转换 NanoVDB 并 GPU 读取 | 中 | 固定版本的 buffer、shader 与平台验证 | 若资产以 DCC 为主，应优先评估成熟通路 |
| 自有树转 NanoVDB | 中到高 | 重分块、两种存储、类型和状态一致性测试 | 可选额外 snapshot 后端 |
| 自有树直接输出自有 GPU snapshot | 中 | 自己维护格式、validator、shader 与优化 | 本 change 设计/实现 CPU 格式，GPU 集成另验收 |
| 精确复刻 OpenVDB/NanoVDB 内存或全部 API | 高 | ABI/版本、工具算法、第三方演进 | 不作为目标 |

互操作必须明确以下成本，而非仅转换数组：

1. **拓扑转换。** 紧凑 root 和标准树层级不同，需要分拆或合并 tile、复制 leaf，不能零拷贝。算法遍历已存 tile/leaf 而非完整 bounds，保留 inactive 非 background 值；孤立点通常容易，巨大常量域可能产生很多目标块。相同叶尺寸仅减少一部分重排，不代表内存兼容。
2. **类型。** float32/int32/向量首批做精确支持，double/half/量化值必须明确精度策略；points、attributes、自定义 grid 和 staggered/MAC 字段不自动落入支持范围。
3. **空间语义。** Core 只存 index space。converter/资产层保留 affine index-to-world、grid name/class、vector interpretation；不在导入时无声改变坐标中心。非线性 transform 不能用一个 Matrix4 近似后宣称无损，须拒绝或另选重采样流程。
4. **依赖。** OpenVDB core 引入线程库等构建依赖；实际读取 DCC `.vdb` 还需支持对应 compression codec。依赖清单按选定 release 锁定，不能照抄历史 Boost/Blosc 组合。NanoVDB 的核心读取结构更轻量，OpenVDB、CUDA、TBB 和压缩库并非所有读取路径的必需项。[依赖说明](https://www.openvdb.org/documentation/doxygen/dependencies.html)、[NanoVDB FAQ](https://www.openvdb.org/documentation/doxygen/NanoVDB_FAQ.html)
5. **错误边界。** 官方示例中的 OpenVDB/NanoVDB 构建与文件 IO 路径使用异常。仓库禁止新增 throw/try/catch；后续接入前必须列明实际调用点，设计显式错误返回改造或已批准外部转换工具进程的退出码/输出校验边界，并按 AGENTS.md 取得该异常路径方案确认，不能写 catch-all 适配器。[官方示例](https://www.openvdb.org/documentation/doxygen/NanoVDB_HelloWorld.html)
6. **GPU。** NanoVDB 固定拓扑可修改数值，不等于适合每帧任意增删节点；它提供 C99/GLSL/HLSL 无指针读取接口，不要求 CUDA。Slang 编译、DX12/Vulkan/Metal 的实际支持仍需工程验证。[NanoVDB 定位](https://www.openvdb.org/about/)、[PNanoVDB 接口](https://www.openvdb.org/documentation/doxygen/PNanoVDB_8h.html)

推荐首先完成语义与 CPU 容器，把原生 snapshot 格式作为小规模可测实现；在生产 GPU reader 定型前，用相同数据比较自有 snapshot 与 NanoVDB。若后续主需求成为 Houdini 缓存播放，优先直接 cook 为 NanoVDB，避免先转自有树再转回；若主需求为交互编辑和一般数值场，则保留自有可编辑树更合适。

## Risks / Trade-offs

- 小 root 域在大均匀场膨胀 → 将大均匀域纳入基准，冻结格式前选择 profile；不把初版推荐宣称为全场景最优。
- 单独一体素仍需一个完整 leaf → 记录叶占用率与每有效体素内存；不为首版引入多种叶编码。
- 多个字段各有树会复制 topology → 首版先保持简单所有权，后续确有多通道需求再评估共享 topology，不把共享可变状态藏进模板。
- GPU 随机 root 二分代价与非一致访问 → 记录 root 数量、访问局部性及实测；后续可增加专用 hash 索引。
- snapshot 重建/上传可能主导动态场成本 → 给出 byte size 与构建时间；增量补丁需独立定义拓扑版本和退休机制。
- active 语义被当成值为零 → CPU/GPU/interop 用例必须覆盖 active=0 与 inactive 非零，SDF 保留 inactive 内部负值。
- 第三方 IO 异常与仓库规则冲突 → 本次不引入该调用链；互操作接入单独处理可恢复失败，不能隐藏约束成本。

## Measured Workloads & Topology Review (MSVC Release /O2, Win32 x64)

| Workload | Nodes (rootTile / int / leaf) | Active Voxels | Node Payload | Root Table Overhead | Snapshot Size | Peak Build Mem | Populate / Prune / BuildSnap / ValSnap | Reads (treeCoh / accCoh / snapCoh / snapRnd) |
| :--- | :---: | ---: | ---: | ---: | ---: | ---: | :---: | :---: |
| 1. Isolated Points (1,000 blocks) | `0 / 1000 / 1000` | 1,000 | 8,203.1 KiB | 35.3 KiB | 6,218.8 KiB | 14,480.7 KiB | `4.28 / 0.42 / 3.96 / 0.66 ms` | `37.7 / 33.7 / 77.6 / 83.9 ns` |
| 2. Narrow-Band SDF (`R=60, bw=3`) | `0 / 8 / 1466` (pre-prune `2575`) | 272,186 | 3,072.8 KiB | 0.3 KiB | 3,057.0 KiB | 6,130.2 KiB | `24.57 / 0.37 / 2.09 / 0.01 ms` | `18.0 / 10.8 / 27.7 / 47.7 ns` |
| 3. Clustered Density (`8 x 32^3`) | `0 / 8 / 448` | 101,696 | 973.1 KiB | 0.3 KiB | 957.3 KiB | 1,930.9 KiB | `2.48 / 0.01 / 0.62 / 0.01 ms` | `17.4 / 9.7 / 28.6 / 49.2 ns` |
| 4a. Uniform `512^3` Fill | `512 / 0 / 0` | 134,217,728 | 8.0 KiB | 18.0 KiB | 16.1 KiB | 54.1 KiB | `0.04 / 0.00 / 0.06 / 0.00 ms` | `16.2 / 16.7 / 57.4 / 66.1 ns` |
| 4b. Uniform `1024^3` Fill | `4096 / 0 / 0` | 1,073,741,824 | 64.0 KiB | 144.0 KiB | 128.1 KiB | 432.1 KiB | `0.26 / 0.01 / 0.40 / 0.02 ms` | `16.7 / 18.8 / 115.3 / 110.1 ns` |

**拓扑复核结论：**
- 在孤立点、窄带 SDF（`11.56 B/active`，Prune 回收 43% 内部叶块且完整保留 inactive `-3.0f` 内部）、簇状密度（`9.80 B/active`，`ReadAccessor` 局部读低至 `9.7 ns/op`）及 `512^3`–`1024^3` 均匀域上，Compact64（`64^3 -> 8^3 -> 8^3`）表现均衡，保留为 v1 冻结 profile。
- **已知局限**：`4096^3` 超大均匀域在 Compact64 下会生成 `262,144` 个 root tile（约 `8 MiB` root 表 + `~18` 步二分）；若未来大世界均匀场成为主场景，可通过新增 `VdbTopologyProfile` 扩展 3 层 internal profile 而无需破坏 v1 兼容性。单次全量重建快照存在约 2x 峰值内存占用。

## Migration Plan

无既有数据迁移。Core 容器、snapshot/CPU view、单元测试、CMake 单一所有权检查与 Release 基准均已通过验证。GPU shader 编译/读回集成与 OpenVDB/NanoVDB converter 留待具体消费方立项后独立验收。

提交和 archive 仍按 AGENTS.md 等待用户明确确认。

## Open Questions

- CPU 典型工作集的尺寸、占据率和编辑频率尚未提供；目前以通用可编辑稀疏场为前提推荐紧凑 profile。
- GPU 首个消费方和目标平台矩阵待确定；设计中的 packed 格式不构成 shader 已验证承诺。
- OpenVDB 需求目前是成本评估；待有真实样本后锁定支持的 grid 类型、transform 与文件版本，不承诺完整兼容。
