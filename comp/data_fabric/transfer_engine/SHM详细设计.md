# SHM Transport 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，核对公开接口、协作流程与验收条件 |
| 阶段 | P0 同机跨进程主机内存传输，单租户 |
| 前置 | [TE 总体设计](详细设计.md) · [Transport 接口契约](Transport详细设计.md) · [分配器映射属性](../allocator/BufferAllocator详细设计.md#memorydesc-与大块初始化) |

## 1. 需求背景与目标

同机 `Set` 的源数据通常已位于 SDK 的普通 DDR，Worker 已在共享内存中预留最终区间。若业务方自行交换文件描述符（FD）并维护映射，SDK、Worker 与独立应用均需处理授权、复用和注销竞争。`SHMTransport` 在首次受理后完成 FD 交付与映射，稳态直接在发起方缓冲与目标区间之间执行一次载荷拷贝。

| 序号 | [概要目标](概要设计.md#21-设计目标与问题映射) | 验收条件 | 阶段 |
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

### 3.2 首次映射、重复访问与安全注销

```mermaid
flowchart LR
    X["发起方 TE"] -->|首次写入或重复读取| S["发起方 SHMTransport"]
    S -->|按需建链| P["提供方 SHMTransport"]
    W["提供方 TE"] -->|登记与注销| P
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 首次写入 | 双方位于同一节点，目标共享范围和方向已授权 | 打开段时不传 FD。首次受理后由后端完成 FD 交付、映射和一次拷贝 | 授权不满足时不得访问。缺少共享能力时只排除该路径 |
| 重复读取 | 目标允许读取，映射窗口、身份和代次仍有效 | 再次命中时无需传 FD 或重新映射，每项只拷贝一次 | 窗口已停用时拒绝取得新访问引用 |
| 注销竞争 | 提供方开始注销，已有拷贝尚未完成 | 停止新访问，既有拷贝完成后才能解除相关映射 | 返回 `K_NOT_READY` 时保留资源，迟到的旧 FD 不得恢复已失效的映射 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | SDK、Worker | 首次同机写入 | 1、5 | [建链、映射与一次拷贝](#shm-建链与一次拷贝) | IT1 |
| UC2 | 独立应用、Worker | 重复读写与安全注销 | 2 | [并发复用与撤销](#uc2-并发复用与撤销) | IT2、IT3 |

## 4. 方案设计

### 4.1 类图

公开成员按 [`shm_transport.h`](../api/transfer_engine/transport/shm/shm_transport.h) 的声明顺序排列。图中 `+` 表示 `public`。`SHMTransport` 为 `final` 类，构造函数为 `explicit`，析构函数及图中 11 个操作均覆盖 [`Transport`](Transport详细设计.md#41-类图) 的虚函数。`RegisterBuffer` 的 `attrs` 默认值为 `nullptr`。文件接口 `RegisterFile`、`UnregisterFile` 沿用基类默认实现，返回 `K_NOT_SUPPORTED`。

#### 后端公开接口

```mermaid
classDiagram
    direction TB
    class SHMTransport {
        +SHMTransport(const std::string &configJson)
        +~SHMTransport()
        +Start() Status
        +RegisterBuffer(const BufferDesc &buffer, Permission mode, Bytes *attrs) Status
        +UnregisterBuffer(const BufferDesc &buffer) Status
        +Query(const BatchID &batchId, RequestID id) Status const
        +AllocateBatch(const BatchID &batchId, size_t requestCount) Status
        +Submit(const BatchID &batchId, const std::vector~RequestID~ &ids, std::vector~Status~ &accepted) Status
        +GetTransferStatus(const BatchID &batchId, RequestID id, std::optional~Completion~ &out) Status
        +Cancel(const BatchID &batchId, RequestID id) Status
        +FreeBatch(const BatchID &batchId) void noexcept
        +Drain() Status
        +Finalize() Status
    }
    Transport <|-- SHMTransport
```

#### 后端内部协作关系

```mermaid
classDiagram
    direction TB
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

`transfer_engine/transport/shm/shm_transport.h` 声明后端和私有 `State`，`shm_transport.cpp` 实现协议及插件导出。独立生成 `libtransport_shm.so`，与 `ShmAllocator` 分别装配。公共接口及 SDK 适配层均不依赖共享映射实现。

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

#### 内部字段与拷贝边界

| 所属记录 | 字段及取值类型 | 使用约束 |
| --- | --- | --- |
| `ShmRegion` | 基址 `void *`、长度 `size_t`、文件偏移 `uint64_t`、借用的文件描述符 `int`、访问上限 `Permission` | 登记方在有效期内保活共享对象。文件描述符的整数值只在所属进程内解释 |
| `ShmMapping` | 映射基址 `void *`、窗口偏移 `uint64_t` 和长度 `size_t`，关联对象身份、会话与代次 | 只允许映射窗口内的授权范围。对象或代次变化后旧窗口不能接收新项 |
| `ShmBatch` | `RequestID → ShmTask` | 仅为已受理下标建立记录。终态仍按原下标查询 |
| `ShmTask` 的请求 | `Request::OpCode`、`void *source`、`uint64_t targetOffset`、`size_t length`、单调时钟截止点 | 按描述和映射窗口换算本进程地址。禁止直接解引用另一进程的虚拟地址 |
| `ShmTask` 的执行状态 | `ShmPhase`、`std::shared_ptr<ShmMapping>`、`std::optional<Completion>` | 复制期间保持映射有效。结果发布后无需为重复查询保留拷贝资源 |

#### 任务状态与并发

| 起点 | 事件及执行方 | 结果 |
| --- | --- | --- |
| `PREPARING` | 推进线程取得映射、复核授权，并与撤销或超时竞争进入拷贝 | 仅竞争成功者进入 `COPYING`。取消或超时先发生时，封闭迟到工作并直接进入 `DONE` |
| `COPYING` | 拷贝线程返回，释放实际访问引用 | 仅该线程发布 `Completion` 并转入 `DONE` |
| `DONE` | 查询线程读取已发布的稳定快照 | 状态不变，结果保留到 `FreeBatch` |

以单项同步保护状态转换。先取得映射引用，再检查任务是否仍可进入拷贝，若已取消立即归还引用。撤销方先在映射表内禁止新引用，再在锁外等旧引用退出。映射引用只覆盖本项实际使用，不能靠保留结果继续保活原始地址。所有状态仅在当前进程有效，重新启动后按新会话和代次重建。

### 4.6 组件接口设计

后端通过以下内部函数推进已受理任务。`Submit` 返回前复制必要字段，不保留请求容器或输出引用。

```cpp
/**
 * @brief Acquire the local mapping needed for the requested shared-memory copy.
 * @param[in] task Accepted task with the authorized target and deadline.
 * @param[out] out Live mapping reference, valid only on success.
 * @return K_OK, K_NOT_READY during setup, or the original mapping error.
 */
Status AcquireMapping(const ShmTask &task, std::shared_ptr<ShmMapping> &out);

/**
 * @brief Copy the validated range while holding the shared mapping.
 * @param[in] task Operation with a checked direction and byte range.
 * @param[in] mapping Pinned mapping valid for the duration of the copy.
 * @return Terminal result after all access has stopped.
 */
Completion Copy(const ShmTask &task, const ShmMapping &mapping);
```

`AcquireMapping` 返回准备中时，任务仍由插件持有。进入 `COPYING` 前重新检查代次、权限、范围、截止点和非重叠条件。无法保证源与目标适合 `memcpy` 时，禁止执行有歧义的拷贝。拷贝开始后由当前执行者独占发布终态的责任。取消或计时线程不得提前释放映射。

## 5. 对外接口

### 5.1 调用接口

参见 [Transport 完整签名](Transport详细设计.md)。内存路径遵守该契约，文件接口沿用默认不支持。`AllocateBatch` 用 `SetBatchData` 安装 `ShmBatch`，受理与查询完成结果时用 `GetBatchData<ShmBatch>` 查原下标。`Query` 不依赖批次私有数据。

| 调用方与时机 | 接口与参数 | 本后端的处理 |
| --- | --- | --- |
| TE 每实例启动一次 | `Start()` | 准备登记表、映射缓存与拷贝推进资源。此阶段不获取对端文件描述符 |
| 段管理按本地登记范围调用 | `RegisterBuffer(buffer, mode, attrs)` | 按真实映射、权限及方向建立能力。纯私有 DDR 无法成为跨进程 SHM 目标 |
| 执行器按候选、按项查询 | `Query(batchId, id) const` | 整项可达返回 `K_OK`，能力缺失返回 `K_NOT_SUPPORTED`。权限拒绝直接报告 |
| 执行器每批首次选中本实例时一次 | `AllocateBatch(batchId, requestCount)` | 用原批大小建立 `ShmBatch`，按原下标关联稀疏的任务槽 |
| 执行器按组选定原下标，可追加 | `Submit(batchId, ids, accepted)` | 队列满的原下标返回 `K_TRY_AGAIN`，无异步副作用。接管后独立推进映射和载荷拷贝 |
| 执行器按已受理项并发查询 | `GetTransferStatus(batchId, id, out)` | 正常在途返回 `K_OK` 与空输出。完成后可重复读取同一份 `Completion`，查询不消费结果 |
| 执行器请求取消单项 | `Cancel(batchId, id)` | 准备阶段可在拷贝开始前终止。已在执行 `memcpy` 时不能提前交付终态，无法独立停止时返回 `K_NOT_SUPPORTED` |
| TE 退出，停止派发后 | `Drain()` | 停止新受理，保留映射及拷贝所需的执行资源 |
| 执行器在该批最后一次后端调用退出后 | `FreeBatch(batchId) noexcept` | 交接全部已接管项后释放 `ShmBatch`，不解除其他批次仍在使用的映射 |
| 段管理撤销原登记时 | `UnregisterBuffer(buffer)` | 停用原登记并排空关联访问。旧窗口不能服务新代次，借用的文件描述符由持有方管理 |
| TE 后台线程完成批次和登记清理后一次 | `Finalize()` | 阻塞等待推进和拷贝线程退出，解除剩余安全映射，释放插件资源 |

除 `FreeBatch` 返回 `void` 外，各接口均返回 `Status`。`attrs` 为可选输出，`mode` 为提供方授予对端的访问上限。`requestCount` 是原批大小，`accepted[j]` 对应 `ids[j]`。`Submit` 调用失败时本次未接管任何项且输出为空。调用成功时逐项检查 `accepted`。队列满的项返回 `K_TRY_AGAIN`，不重提、不换路。

每次成功的 `AllocateBatch` 对应一次非阻塞的 `FreeBatch`，即使后续所有项均被拒绝也须配对。建批失败由插件回滚，本次不调用 `Submit` 和 `FreeBatch`。

`GetTransferStatus` 成功且 `out` 为空表示仍在途。查询失败不能据此释放引用。`Drain` 非阻塞地启动排空。正常运行时可独立回收批次或注销登记，无需先退出实例。注销尚未完成时返回 `K_NOT_READY` 并保留登记。并发调用、超时和回收规则见 [Transport 接口契约](Transport详细设计.md#54-transport-接口契约)。

SDK 已打开目标段。Worker 授予 SDK 对 `[blockBase + 256, blockBase + 768)` 的写权限，`data` 指向至少 512 字节的可读内存。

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

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | 提供方与访问方 | 整块登记、授权后的 FD 交付和首次映射 | 同机进程、共享对象和已授权的段 | IT1 验证定位和一次拷贝 |
| P0 | SHMTransport | 重复读写、复用映射与并发撤销 | 有效映射、可控拷贝进度和登记代次 | IT2、IT3 验证方向、排空及旧窗口失效 |
| 宿主联调 | SDK 与 Worker | 区分读副本与业务直接视图 | 宿主已有的读引用 | IT3 中直接视图独立保活，无额外载荷搬运 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `shm_transport_test.cpp` | 真实映射与授权 | 私有映射、记账 FD、同一对象连续及不连续偏移、权限收窄 | 只有真实可共享且满足权限的范围能作为跨进程目标。`Query` 不建立映射 | 共享判定和两种方向的允许、拒绝分支 |
| `shm_mapping_test.cpp` | 地址换算 | 非零映射起点、末尾越界、整数溢出和失效代次 | 合法请求命中正确字节，非法请求无拷贝，旧窗口不能恢复 | 窗口首尾、溢出和代次变化 |
| `shm_transport_test.cpp` | 取消与发布 | 分别在准备和拷贝中取消，完成后并发重复查询 | 不得提前解除映射，至多一次拷贝，终态稳定 | 覆盖准备失败、正常复制和终态复查 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 1、5 | 两个进程以未登记 DDR 写入共享目标 | 大块起点偏移 8192 字节，块内偏移 256 字节，长度 512 字节。首次访问前不建立映射 | 核对文件偏移 `[8448, 8960)` 和邻接保护字节，首次只交付一次 FD |
| IT2 | UC2，目标 2 | 多线程反复读取同一窗口 | 对只读区间再提交写入 | 复用映射，每次成功读取只拷贝一次，写入不投递 |
| IT3 | UC2，目标 2 | 应用另持直接视图并发起独立拷贝 | 拷贝中注销，延迟交付旧代次的 FD | 注销先返回忙，不重新安装旧映射，排空后才解除。业务视图引用独立有效 |

### 8.3 性能与恢复验证

固定 NUMA 放置、并发度和数据尺寸，分别测首笔、稳态和同机直接视图。对照原有路径记录端到端平均时延、P99、P99.99 和 PMax。新进程沿用相同地址时验证旧窗口不会命中，超时后无提前复用，释放后 FD 与映射占用回到基线。
