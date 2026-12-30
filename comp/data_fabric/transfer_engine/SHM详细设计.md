# SHM Transport 详细设计

| 属性 | 内容 |
| --- | --- |
| 创建 / 修改 | 2026-12-30 / 2026-12-30 |
| 阶段 | P0 同机跨进程主机内存传输，单租户 |
| 前置 | [TE 总体设计](详细设计.md) · [Transport 接口契约](Transport详细设计.md) · [分配器映射属性](../allocator/BufferAllocator详细设计.md#memorydesc-与大块初始化) |

## 1. 需求背景与目标

同机 `Set` 的值通常已经位于 SDK 的普通 DDR。Worker 在共享内存中预留对象后，SDK 可以直接把值写到该对象。SHM Transport 负责在两端建立可复用的映射，稳态只执行一次载荷拷贝。

| 序号 | [概要目标](概要设计.md#21-设计目标与问题映射) | 本模块的验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | SDK 提交原 DDR 地址。首次选中 SHM 时完成授权、FD 交付及映射 | P0 |
| 2 | 多个业务入口复用协议实现 | `READ` 和 `WRITE` 复用同一授权窗口，每项只执行一次拷贝 | P0 |
| 5 | 独立接入 | P2P 与 EMBEDDED 均无需调用者传递 FD 或执行映射 | P0 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 含义与有效期 |
| --- | --- |
| 共享对象 | 提供方持有的共享内存实体。多个进程内的 FD 数值可以不同 |
| 登记范围 | 提供方发布的虚拟地址范围，关联共享对象中的起始偏移、权限和登记代次 |
| 映射窗口 | 发起方将共享对象的获准区间映射到本进程。仅在身份、会话、代次和权限有效时复用 |

### 2.2 本模块职责

```mermaid
flowchart TB
    H["独立应用 · SDK · Worker"] --> E["TransferEngine"]
    H --> A["Allocator"]
    A -.-> L["Plugin"]
    E -.-> L
    E --> X["TransferExecutor"]
    E --> S["SegmentManager"]
    X -->|请求解析| S
    S -->|段描述交换| C["ControlPlane"]
    S -->|属性探测| P["Platform"]
    S -->|登记| T["Transport"]
    X -->|提交与查询| T
    T --> IX["HIXL"]
    T --> IS["SHM"]
    T --> IT["TCP"]
    T --> IU["UB"]
    classDef normal fill:#EDF3F9,stroke:#7A96AF,color:#17334C,stroke-width:1px
    classDef focus fill:#12375D,stroke:#082744,color:#FFFFFF,stroke-width:3px,font-weight:bold
    class H,A,L,E,S,C,X,P,T,IX,IT,IU normal
    class IS focus
```

深色标出 **SHM**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

`SHMTransport` 是同机数据传输后端。提供方核验可导出的共享对象，发起方在第一次实际需要时建立本地映射。传输完成表示约定字节已可见，两端均不再被本次操作访问。

### 2.3 协作方职责

| 方向 | 模块 | 交接 |
| --- | --- | --- |
| 上游 | [SegmentManager](SegmentManager详细设计.md) | 交付稳定的本地描述、登记代次和对端权限上限。发布经后端核实的共享能力 |
| 上游 | [TransferExecutor](TransferExecutor详细设计.md) | 按 `BatchID` 和原 `RequestID` 查询、提交并收取终态。建链前已取得访问引用 |
| 下游 | 对端 `SHMTransport`、操作系统 | 经授权通道交付 FD，建立、复用并最终解除本地映射 |
| 协作方 | 宿主 | 保活原始内存、对象及业务引用，管理淘汰和归还。宿主决定是否直接交付业务视图 |

## 3. 典型使用场景（UseCase）

### 3.1 同机写入与读取

```mermaid
flowchart LR
    A["SDK 或独立应用"] -->|WRITE 提交原地址| S["同机 SHM 路径"]
    S -->|READ 填充调用方缓冲| A
```

| 操作 | 前置条件 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| SDK 写入未发布对象 | 源可读，Worker 的共享目标获准写入 | 一次拷入最终区间，成功后由 SDK 请求发布 | 写入未成功则不发布。未确认访问结束前保留两端内存 |
| 应用读取到自有 DDR | 源共享对象获准读取，发起方接收区可写 | 一次拷回接收区。后续使用与源映射解耦 | 越界或权限失败直接报告。等待超时不得复用接收区 |

**同机 Get 的直接视图。** DataSystem 可通过原有读引用交付共享对象的视图。应用持有源数据时没有载荷搬运，不能用一次传输完成代替视图归还。需要独立副本时才提交上述 `READ`。直接视图与后端映射能否共用同一份映射记录仍需联调确认，当前 TE 传输接口不交付视图或裸 FD。

### 3.2 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | SDK、Worker | 首次同机写入 | 1、5 | 4.3 建链、映射与一次拷贝 | IT1 |
| UC2 | 独立应用、Worker | 重复读写与安全注销 | 2 | 4.3 并发复用与撤销 | IT2、IT3 |

## 4. 方案设计

### 4.1 类图

```mermaid
classDiagram
    Transport <|-- SHMTransport
    SHMTransport *-- ShmRegion : 本地登记
    SHMTransport o-- ShmMapping : 映射缓存
    SHMTransport ..> ShmBatch : 关联批次
    ShmBatch *-- ShmTask : 原下标
    ShmTask --> ShmPhase : 当前阶段
    ShmTask o-- ShmMapping : 拷贝期间保活
    ShmTask ..> Completion : 保存终态
```

后端实例维护登记与映射。批次记录只承接实际分配给本实例的下标。映射引用与任务记录具有独立的释放条件。

### 4.2 开发视图

模块声明见 [`shm_transport.h`](../api/transfer_engine/transport/shm/shm_transport.h)。覆盖的接口遵循 [`transport.h`](../api/transfer_engine/transport/transport.h) 的入参、出参与完成约定。

`transfer_engine/transport/shm/shm_transport.h` 声明后端和内部记录，`shm_transport.cpp` 实现协议及插件导出。独立生成 `libtransport_shm.so`，与 `ShmAllocator` 分别装配。公共接口及 SDK 适配层均不依赖共享映射实现。

### 4.3 关键交互

#### 启动与登记

TE 调用 `Start`，后端准备同机 FD 交付能力及异步推进资源。启动失败按逆序释放已创建资源。平台或分配器提供的本机映射依据随 [`BufferDesc::Attributes("shm")`](Platform详细设计.md) 交给后端，`ShmRegion` 保存借用信息。对外发布的 `attrs` 只包含建链定位所需的对象身份、获准窗口和访问依据，不含可直接使用的进程内句柄。

#### SHM 建链与一次拷贝

同机跨进程 `WRITE` 将发起方缓冲拷入对端共享区，`READ` 将共享区拷回发起方缓冲。发起方可以使用未登记的普通 DDR，方向分别要求本地可读、可写。目标必须已登记、获准访问且支持共享映射。私有 DDR 可作为发起方缓冲，但不能直接充当跨进程 SHM 目标。

**登记目标。** SHM Transport 复用分配方给出的映射信息，核验整块是否由同一共享对象覆盖，映射权限、对象大小和文件偏移是否满足要求。相邻虚拟映射可以构成同一大块，前提是对象相同、字节偏移连续、全程共享且权限满足要求。一次请求仍须落在同一登记块中。仅用于记账的 FD 不能证明数据可共享。外部地址缺少可核实的映射与导出依据时，不发布该范围的 SHM 目标能力。若仅能交付读写 FD，无法限制对端只写，则不能用该 FD 实现 `WRONLY` 直访。

**按需建链。** `OpenSegment` 交换经授权的描述，不传递 FD。`Query` 只检查同机条件、方向、范围及可用能力。下图以同机 Set 为例。两端 SHM Transport 负责授权通道上的 FD 交付，发起端建立并复用映射。应用、SDK 和 Worker 业务代码无需收发 FD 或调用 `mmap`。P2P 与 EMBEDDED 使用相同的后端契约。缺少可用的授权交付通道时排除 SHM 路径。不得将提供方的 FD 数值当作本地 FD 使用。

```mermaid
sequenceDiagram
    participant T as TransferExecutor
    participant S as SDK 侧 SHMTransport
    participant B as ShmBatch
    participant M as ShmMapping
    participant W as Worker 侧 SHMTransport
    T->>S: Query 检查本地可读和目标可写
    S-->>T: 可执行
    T->>S: AllocateBatch 准备 ShmBatch
    T->>S: Submit 提交 WRITE
    S->>B: 按原下标保存 ShmTask 和截止点
    S-->>T: 已受理
    opt 无有效映射
        S->>W: 请求目标块的映射能力
        W->>W: 对照 ShmRegion 核实授权、登记代次和对象
        W-->>S: 通过授权通道交付 FD
        S->>M: 核实对象并建立映射
    end
    S->>M: 校验窗口并取得本次引用
    S->>S: Copy 将原始 DDR 一次拷入目标区间
    S->>M: 释放本次引用
    S->>B: 保存 Completion 并发布就绪
    T->>S: GetTransferStatus 查询本项
    S-->>T: 返回已保存的拷贝结果
    T->>S: 整批结束后 FreeBatch
```

`Submit` 快速受理，SHM 后端自行推进建链和一次载荷拷贝。映射命中时不重复传 FD。`GetTransferStatus` 只读已发布的状态，拷贝未完成时输出为空，不能触发第二次拷贝。

**地址换算。** `targetOffset` 是目标进程发布的虚拟地址。TE 校验起点和长度，SHM 通过 `GetRequest` 取得目标块的授权描述，按发布基址计算块内偏移 `delta`，再换算为本进程的映射地址。下式中的地址按字节计。

```text
delta = request.targetOffset - block.address
objectOffset = shm.offset + delta
localAddress = mappingBase + (objectOffset - mappingOffset)
```

其中 `mappingOffset` 为本地映射对应的对齐文件偏移。计算前校验范围、对象长度和整数溢出。例如大块起点在共享对象内偏移 8192 字节，目标为块内第 256 字节起的 512 字节，实际拷贝区间为 `[8448, 8960)`。业务层无需再次提供文件偏移。

**复用与撤销。** 复用前确认对端实例、登记代次、共享对象、映射窗口、会话和权限均匹配。注销或换代时停用旧映射，等待已受理的访问结束后再解除映射。宿主负责原分配和业务视图的生命周期。

在相加前用剩余长度检查边界，在相减前确认被减数不小于起点。普通页与大页都按实际映射粒度校验。已计入发布地址的对象头不再重复相加。映射对齐导致的额外范围不能扩大授权。

#### UC2 并发复用与撤销

```mermaid
sequenceDiagram
    participant R as SegmentManager
    participant W as 提供方 SHMTransport
    participant S as 发起方 SHMTransport
    participant M as ShmMapping
    S->>M: 在同一同步范围内核对代次并取得引用
    R->>R: 停止发布、授权和取得新引用
    R->>W: 关闭本代的交付入口，协调撤权
    W->>S: 撤销该代映射的访问资格
    S->>M: 阻止新引用
    opt 仍有拷贝或撤销未确认
        W-->>R: K_NOT_READY
        S->>M: 旧 ShmTask 结束并归还引用
    end
    S->>M: 最后引用退出后解除映射
    S-->>W: 确认该代不再访问
    R->>W: 以原描述调用 UnregisterBuffer
    W-->>R: K_OK
```

图示为撤销所需的逻辑交接。`SegmentManager` 在撤权未完成时向宿主返回 `K_NOT_READY`，由宿主按原批次重试。命中有效缓存时无需逐笔向提供方确认。并发首次访问可共用一次映射准备，各任务分别检查权限和截止点。撤销与异步建链竞争时，迟到的 FD 经核验已失效则关闭，禁止安装。关闭提供方的 FD 不能证明对端映射已解除。若失联且无法确认停止访问，保留受影响范围并上报。

#### 排空与退出

`Drain` 停止新登记和提交，已接管的任务继续推进。只有 TE 收齐结果、释放批次并确认注销后，才在后台调用 `Finalize` 等待执行线程和回调结束。各进程只关闭自己取得的 FD，原始借用 FD 始终由原分配方保活和释放。

### 4.4 模块依赖图

```mermaid
flowchart LR
    S["SegmentManager"] -->|登记与注销| H["SHMTransport"]
    X["TransferExecutor"] -->|提交与查询| H
    H <-->|授权交付与撤销| R["对端 SHMTransport"]
    H --> O["本机共享映射与 memcpy"]
```

### 4.5 关键数据结构

**内部实现示意包含 6 个自有核心类型，1 个类、4 个结构体和 1 个枚举。** 以下列出必要状态，复用基类的 `BatchID`、`RequestID`、`BufferDesc` 和 `Completion`，不增加用户请求字段。

| 类型 | 核心状态 | 生命周期 |
| --- | --- | --- |
| `class SHMTransport` | 本地登记表、映射缓存、推进资源、受理开关 | 每 TE 一个启用的实例 |
| `struct ShmRegion` | 本地基址与长度、借用 FD、共享对象身份、文件偏移、代次、权限上限 | `RegisterBuffer` 建立，确认撤销后释放 |
| `struct ShmMapping` | 对端实例、会话、对象身份、代次、权限、窗口偏移与长度、映射基址、引用和停用状态 | 首次需要时建立，失效或退出时排空解除 |
| `struct ShmBatch` | 原下标到 `ShmTask` 的槽位，归属后端批次私有数据 | 建批成功后可追加不同下标，`FreeBatch` 时回收 |
| `struct ShmTask` | 方向、发起方地址、目标地址、长度、截止点、可选映射引用和 `Completion` | 从受理到结果交接。保留终态供并发重复读取 |
| `enum class ShmPhase` | `PREPARING` 等待映射，`COPYING` 已取得访问权，`DONE` 可读取结果 | 每项独立。未进入拷贝即失败可直接转到 `DONE` |

#### 任务状态与并发

| 起点 | 事件及执行方 | 结果 |
| --- | --- | --- |
| `PREPARING` | 推进线程取得映射、复核授权，并与撤销或超时竞争进入拷贝 | 仅竞争成功者进入 `COPYING`。取消或超时先发生时，封闭迟到工作并直接进入 `DONE` |
| `COPYING` | 拷贝线程返回，释放实际访问引用 | 仅该线程发布 `Completion` 并转入 `DONE` |
| `DONE` | 查询线程读取已发布的稳定快照 | 状态不变，结果保留到 `FreeBatch` |

以单项同步保护状态转换。先取得映射引用，再检查任务是否仍可进入拷贝，若已取消立即归还引用。撤销方先在映射表内禁止新引用，再在锁外等旧引用退出。映射引用只覆盖本项实际使用，不能靠保留结果继续保活原始地址。所有状态仅在当前进程有效，重新启动后按新会话和代次重建。

### 4.6 组件接口设计

下面是后端内部函数的建议签名。运行于已受理任务的推进路径。`Submit` 返回前复制必要字段，不保留请求容器或输出引用。

```cpp
/// @param[in] task Accepted task with the authorized target and deadline.
/// @param[out] out Live mapping reference, valid only on success.
/// @return K_OK, K_NOT_READY during setup, or the original mapping error.
Status AcquireMapping(const ShmTask &task, std::shared_ptr<ShmMapping> &out);

/// @param[in] task Operation with a checked direction and byte range.
/// @param[in] mapping Pinned mapping valid for the duration of the copy.
/// @return Terminal result after all access has stopped.
Completion Copy(const ShmTask &task, const ShmMapping &mapping);
```

`AcquireMapping` 返回准备中时，任务仍由插件持有。进入 `COPYING` 前重新检查代次、权限、范围、截止点和非重叠条件。无法保证源与目标适合 `memcpy` 时，禁止执行有歧义的拷贝。拷贝开始后由当前执行者独占发布终态的责任。取消或计时线程不得提前释放映射。

## 5. 对外接口

### 5.1 调用接口

参见 [Transport 完整签名](Transport详细设计.md)。内存路径遵守该契约，文件接口沿用默认不支持。`AllocateBatch` 用 `SetBatchData` 安装 `ShmBatch`，受理与查询完成结果时用 `GetBatchData<ShmBatch>` 查原下标。`Query` 不依赖批次私有数据。

| 接口 | SHM 行为 |
| --- | --- |
| `RegisterBuffer` | 按真实映射、权限及方向建立能力。纯私有 DDR 无法成为跨进程 SHM 目标 |
| `Query` | 整项可达返回 `K_OK`，能力缺失返回 `K_NOT_SUPPORTED`。权限拒绝直接报告 |
| `Submit` | 队列满的原下标返回 `K_TRY_AGAIN`，无异步副作用。接管后独立推进映射和载荷拷贝 |
| `GetTransferStatus` | 正常在途返回 `K_OK` 与空输出。完成后可重复读取同一份 `Completion`，查询不消费结果 |
| `Cancel` | 未能单独停止时返回 `K_NOT_SUPPORTED`。取消意图不替代访问终态 |

以下示例由 SDK 在目标段已打开、Worker 授权了 512 字节且 `data` 可读时执行。

```cpp
Request put{Request::OpCode::WRITE, data, workerSeg, blockBase + 256, 512};
auto result = sdkTe.TransferSync({put});
```

SDK 检查 `result.callStatus`，受理后再检查 `result.tasks[0].state`。只有 `kCompleted` 才能进入业务发布。`READ` 使用同样的目标定位，`source` 指向调用方可写的接收区。

### 5.2 部署与初始化参数

实现名为 `shm`，插件在实现文件中导出 `DS_EXPORT_PLUGIN(TransportFactory, "shm", SHMTransport, Auto())`。传输名单为空时按内置规则发现。显式名单不含 `shm` 时不启动。启用后端不等于每个共享对象都可向特定会话导出。

### 5.3 环境变量

本设计不增加环境变量，不要求业务提供 FD 通道配置或回调。

## 6. 约束与风险

### 6.1 约束

读写 FD 搭配进程内的写映射不能单独证明跨进程只写隔离。不能满足权限上限时不得发布或使用越权能力。能力缺失可以排除候选，明确的权限拒绝不得通过其他路径绕过。

### 6.2 性能与资源上限

**映射查找和载荷拷贝均在关键路径。** 对同一有效窗口内 N 次成功读写，首笔需要一次 FD 交付及映射，后续命中时两项开销均为零。载荷拷贝合计 N 次，总字节数等于各项长度之和。并发读者持有自己的映射引用，映射表锁不得跨越授权通道交互、`mmap` 或 `memcpy`。单独观测首次映射时延、映射命中率、活动窗口数、拷贝字节和等待撤销的范围数。

### 6.3 风险与诊断

| 故障或竞争 | 处理与恢复 |
| --- | --- |
| 映射声明和可靠事实矛盾 | 返回 `K_INVALID`，报告范围下标和偏移，撤销本批新增登记 |
| 建链失败、映射失败 | 保留实际失败阶段。只有确属投递前建链失败且旧任务不能再访问时，才允许 `K_CONNECT_FAILED`、`UNCHANGED`、0 字节的回退判断 |
| 等待到期或拷贝中发生执行超时 | `Wait` 到期返回 `K_PENDING`。执行超时须等已开始的访问结束再报告，记录目的端实际影响 |
| 注销时对端失联 | 记录实例、代次、在途数和撤销阶段，隔离未确认范围。日志不输出访问凭据 |

## 7. 落地步骤

| 阶段 | 交付 | 完成条件 |
| --- | --- | --- |
| P0 同机进程 | 整块核验、授权 FD 交付、一次拷贝 | IT1、IT2 通过 |
| 宿主联调 | 复用与撤销、单独核对视图引用 | IT3 通过。原有直接视图路径无额外载荷搬运 |

## 8. 测试方案

### 8.1 单元测试（UT）

`tests/ut/transfer_engine/shm_transport_test.cpp` 覆盖私有映射、记账 FD、同一对象的连续和不连续偏移、末尾越界、非零映射起点、权限收窄及地址溢出。验证 `Query` 不执行映射，重复状态查询不执行拷贝。

### 8.2 集成与系统测试（IT / ST）

| 测试 | 用例 | 操作与断言 |
| --- | --- | --- |
| IT1 | UC1 | 两进程以未登记 DDR 写入共享目标，核对偏移 8448 到 8960 的内容及邻接保护字节。首次只交付一次 FD |
| IT2 | UC2 | 多线程反复读取同一窗口。应复用映射、每项一次拷贝。只读授权下的写入不得投递 |
| IT3 | UC2 | 在拷贝中注销，先返回忙。延迟交付旧代次的 FD，核验旧映射不重新安装，排空后才解除。让应用另持视图，检查业务引用独立有效 |

### 8.3 性能与恢复验证

固定 NUMA 放置、并发度和数据尺寸，分别测首笔、稳态和同机直接视图。对照原有路径记录平均、P99、P99.99 和最大端到端时延。新进程沿用相同地址时验证旧窗口不会命中，超时后无提前复用，释放后 FD 与映射占用回到基线。
