# TransferExecutor 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，核对公开接口、协作流程与验收条件 |
| 阶段 | P0 受理与完成，协议联调验证选路和故障隔离 |
| 前置 | [TransferEngine 总篇](详细设计.md) · [Transport 契约](Transport详细设计.md#51-调用接口) |

## 1. 需求背景与目标

同一批请求可能由 SHM、UB 和 HIXL 分别执行。后端能够合批、分片和乱序完成，应用仍须按原下标等待单项或整批结果。若各协议分别处理选路、取消和超时，调用方难以区分提交拒绝、等待到期和数据访问结束。

`TransferExecutor` 统一管理请求解析、候选选择、逐项受理与结算。同步入口复用异步提交和等待，后端负责原生投递与完成确认。执行器只在明确满足条件时重选路径，避免重复写入。

| 序号 | 目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 固定顺序选中首个可行后端。拒绝、建链失败及已投递失败分别处理 | P0 |
| 2 | 多入口共用一次执行 | 同步和异步的同一请求在相同条件下得到一致结果。乱序完成不改变下标 | P0 |
| 4 | 扩展后端 | 新增后端不改变批次关联、等待或超时机制 | 后端联调 |

## 2. 需求边界

执行器从入口取得只读请求，向调用者交付受理状态和可查询的结果。它负责保证每项只结算一次，宿主仍保有原数据的所有权。

### 2.1 关键概念

| 概念 | 作用域与持有期 |
| --- | --- |
| 执行批次 | 同一次提交的所有原始请求。最后一项结算后还须等相关后端调用退出 |
| 批内下标 | `RequestID` 指向一笔原始请求，跨后端分组和重新选路保持不变 |
| 执行引用与查询引用 | 前者保持工作可推进，后者保证结果可重查。销毁其中一种不强制释放另一种 |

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
    class H,A,L,E,S,C,P,T,IX,IS,IT,IU normal
    class X focus
```

深色标出 **TransferExecutor**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

| 位置 | 职责与交接 |
| --- | --- |
| 提交调用线程 | 校验批次，准备各项，选路并直接提交就绪项，报告受理决定 |
| TE 进度线程 | 推进等待刷新和已接管的项，收取稳定结果，裁决超时、取消和安全回退 |
| 应用等待线程 | 按单项或整批读取已发布结果。等待不推进设备，不消费结果 |

### 2.3 协作方职责

| 协作方 | 输入与输出 |
| --- | --- |
| 上游 [TransferEngine](详细设计.md#51-调用接口) | 负责实例就绪和生命周期，将同一套请求交给执行器，面向应用保持同步和异步语义 |
| 下游 [SegmentManager](SegmentManager详细设计.md) | 解析本地和目标区间，返回稳定描述与访问引用，协调远端段查新 |
| 下游 [Transport](Transport详细设计.md) | 核验整项可行性、逐项接管，管理容量、分片和连接，报告 `Completion` |
| 宿主 | 保持内存、业务版本和原分配有效，处理业务级重试、结果交付和回收 |

## 3. 典型使用场景（UseCase）

### 3.1 一批写入中只等待一项

```mermaid
flowchart LR
    H["SDK 所用的 TransferEngine"] -->|提交请求 0、1| X["TransferExecutor"]
    X -->|受理两个下标，逐项交付| H
```

| 操作 | 前置条件 | 正常结果 | 异常时的动作 |
| --- | --- | --- | --- |
| 异步提交 | 两个目标均已授权，写入不冲突 | 按原下标取得编号 | 全部因队列满被拒绝时没有有效批次。部分拒绝只报告对应下标 |
| 立即查看项 1 | 批次已受理 | 取得该项的状态 | `K_PENDING` 时保活缓冲。队列拒绝的项可单独处理 |
| 等待整批 | 仍持有批次句柄 | 所有项结束后给出汇总 | 不能把单项成功解释为整批成功 |

### 3.2 批量受理、拒绝与首次建链失败

```mermaid
flowchart LR
    A["SDK 或独立应用"] -->|提交五项| E["TransferEngine 入口"]
    E -->|分派整批| X["TransferExecutor"]
    X -->|按原下标结算| E
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 部分受理 | 一次提交 5 项，某后端收到原下标 0、2、4，只有下标 2 被拒绝 | 调用方获得批次和 5 个原编号，可单独等待下标 4 | 下标 2 因队列满返回 `K_TRY_AGAIN`，不换路、不排队重试 |
| 首次建链失败 | 已受理项尚未投递，后端确认该次尝试不再访问内存 | 满足[回退条件](#建链失败后的自动回退)时保留原下标和截止点，按原顺序检查下一候选 | 无候选时保留建链错误。写入影响未知时禁止自动重放 |
| 等待或取消 | 应用仍持有批次和业务缓冲 | 单项可先于整批完成，取消后通过 `Wait` 确认实际结果 | 等待到期返回 `K_PENDING`，不自动取消，也不允许提前归还缓冲 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | SDK | 不同后端部分接管 | 1、2 | [批次与受理](#批次与受理) | IT1 |
| UC2 | 独立应用 | 逐项等待与取消 | 2 | [完成与故障处理](#完成与故障处理) | IT2 |
| UC3 | 后端开发者 | 首次建链失败 | 1、4 | [安全回退](#建链失败后的自动回退) | IT3 |

## 4. 方案设计

### 4.1 类图

公开成员按 [`transfer_executor.h`](../api/transfer_engine/core/transfer_executor.h) 的声明顺序排列。图中 `+` 表示 `public`。

```mermaid
classDiagram
    direction TB
    class TransferExecutor {
        +Submit(const std::vector~Request~ &requests, BatchID &batchId, std::vector~RequestID~ &requestIds) Status
        +Advance(const BatchID &batchId, RequestID id) void
        +RequestCancel(const BatchID &batchId, RequestID id) Status
    }
    TransferEngine *-- TransferExecutor
    TransferExecutor *-- Batch : 推进至收尾
    Batch *-- Request : 按原下标保存
    Batch --> Record : 持有并发布结果
    Record ..> Batch : 仅执行期间借用
    BatchID --> Record : 共享只读查询
    Record *-- TransferTaskStatus
    TransferExecutor ..> SegmentManager : 取得访问引用
    TransferExecutor ..> Transport : 按实例分组
    Transport ..> Completion
```

[`route.h`](../api/transfer_engine/core/route.h) 的两个自由函数与执行器位于同一模块。两者均不持有后端实例。

| 函数签名 | 调用时机与交付结果 |
| --- | --- |
| `std::vector<std::string> MemoryOrder(std::set<std::string> enabled, bool sameHost, bool ascendHbm)` | 初始化时按启用集合和场景生成稳定的候选顺序 |
| `Status SelectRoute(const BatchID &batchId, RequestID id, const std::vector<std::reference_wrapper<Transport>> &ordered, size_t &selected)` | 提交前依次询问候选。成功时 `selected` 为本次候选列表中的下标，失败时等于 `ordered.size()` |

| 类型 | 创建与回收 | 负责的状态 |
| --- | --- | --- |
| `TransferExecutor` | TE 初始化时准备，停止新工作后继续推进至收尾 | 活跃批次、每场景候选顺序与进度 |
| `Batch` | 每次调用一份，批次不再追加且后端收尾结束后释放 | 原请求、截止点、资源引用、插件私有槽与当前归属 |
| `BatchID::Record` | TE 创建，最后一份查询与执行引用退出后释放 | 终态和等待条件。用户保留结果不占用原生任务额度 |

### 4.2 开发视图

模块声明见 [`transfer_executor.h`](../api/transfer_engine/core/transfer_executor.h) 和 [`route.h`](../api/transfer_engine/core/route.h)。

| 源码位置 | 交付内容 |
| --- | --- |
| `transfer_engine/core/transfer_executor.h`、`.cpp` | 主库内部实现受理、进度和结算。批次记录和结果发布跟随执行器实现 |
| `transfer_engine/core/route.h`、`.cpp` | 内部函数 `SelectRoute` 与初始化顺序生成，独立单测，调用线程直接执行 |
| `transfer_engine/transport/` | 复用后端契约，各实例自行安排队列和工作线程 |

### 4.3 关键交互

#### 请求执行

```mermaid
sequenceDiagram
    participant E as TransferEngine
    participant X as TransferExecutor
    participant S as SegmentManager
    participant T as Transport
    participant R as BatchID::Record
    E->>X: Submit(requests, batchId, requestIds)
    X->>X: 创建 Batch，固定原下标和截止点
    loop 每个 Request
        X->>S: ResolveMemory，核对两端
        alt 命中就绪范围
            S-->>X: 返回描述和访问引用
            X->>T: SelectRoute 依次调用 Query
        else 需刷新远端描述
            S-->>X: 安排查新，其他项继续
        else 越界或权限不足
            X->>R: 记录该项错误
        end
    end
    loop 各实例的就绪下标
        X->>T: 首次 AllocateBatch，然后 Submit
        T-->>X: accepted 与下标子序列一一对应
    end
    X-->>E: 返回受理状态，成功才交付有效编号
    S-->>X: 刷新完成后复核未过期项
    X->>X: 只将仍需执行的项重新送入选路
```

##### 批次与受理

`TransferSync` 在内部封装异步提交和等待。两种入口共用受理规则、选路、Transport、执行预算和完成处理。`TransferExecutor` 为一批请求建立一份执行状态，按原输入下标记录结果。同步调用持有这份状态直到返回。异步调用交付以下两个标识。

| 标识 | 生成与使用 | 有效范围 |
| --- | --- | --- |
| `BatchID` | TE 创建的可复制本地句柄，副本共享查询记录。`Wait(batchId)` 等待全批 | 创建它的 TE 实例。可在同一进程内传给其他模块或线程 |
| `RequestID` | 强类型的原输入下标，`requestIds[i]` 的值为 i，从 0 开始。配合批次句柄用于单项等待和取消 | 仅在该批次中解释。分组、分片、乱序完成和换路不改变原下标 |

TE 在选路前建立批次执行记录，同步路径使用相同的内部标识。TE 检查句柄是否有效、是否属于当前实例以及请求下标是否越界。不同批次可以有相同的下标，调用方负责将编号与原批次配对。以下三项逻辑请求属于同一批次。

```text
输入下标 0   已发布 DRAM → HBM 页 0          内存传输
输入下标 1   A 的 SSD → B 的 HBM 页 1       读盘 → 网络 → 设备同步
输入下标 2   本地 HBM 页 2 → SSD 私有区间    存储写入
```

即使下标 2 的写入先完成，调用方仍用 `requestIds[2]` 查询它。后端归并设备分片，TE 按批次、原下标和当前后端核对结果并防止重复结算。持盘方合并相邻 I/O 时须保留各项的覆盖关系。

1. 校验引擎、批次和参数。拒绝同一批次内无顺序保证的冲突写入。整批拒绝不得留下已下发的操作。
2. 按 TE 实例、地址域、`source` 和 `length` 查找本地登记。按[发起方缓冲的登记要求](SegmentManager详细设计.md#发起方缓冲的登记要求)复用已有登记描述。未登记的普通 DDR 直接使用请求地址，本地登记指针为空。核对范围、方向及设备上下文。
3. 按目标类型复核打开段时取得的权限，本地段按本实例登记限制校验。内存按段及发布地址定位唯一成员，远端完全未命中时按[段刷新规则](SegmentManager详细设计.md#段引用的关闭与刷新)异步查新。存储在目标段内按 `Location.locId` 查询实例和条目，核对成员定位字段，检查实际偏移、长度、对齐和权限。宿主与提供方在提交前验证业务位置和分配身份，单凭地址无法区分同址复用前后的调用意图。
4. 安装在途引用后才能向后端下发。单项范围无效只影响该项。下发失败时，仅对已经确定不会继续访问的操作解除引用。
5. `TransferAsync` 受理后返回 `K_OK`，交付 `batchId` 和与输入等长、同序的 `requestIds`。调用方可销毁请求描述数组，须继续保留被访问的业务资源。整批拒绝时输出无效的 `BatchID` 和空列表。

**执行和查询分别持有引用。** TE 持有批次执行状态至工作完成。各项安全结束并完成交接后释放相应访问引用。后端任务额度、批次私有记录和用户查询结果分别回收，详见[批次生命周期](Transport详细设计.md#后端批次的创建与回收)。提前销毁 `BatchID` 不取消执行，保留副本只延长查询记录的寿命。

##### 提交队列已满

内存直传时，调用线程为就绪项选路并调用 `Submit`。`Query` 只判断能否执行，不预留队列空间。实际提交时后端没有容量，在 `accepted[j]` 返回 `K_TRY_AGAIN`，保证未接管、无数据访问且不会产生完成事件。TE 撤回该次尝试的在途记录，不再查询该项、不等待空位、不把该项放入后台重试队列。

**队列满时直接报告 `K_TRY_AGAIN`，本项停止选路。** 即使其他后端也能访问同一范围，TE 也不再查询或提交该项。后端按项拒绝时，`Submit` 本身可返回 `K_OK`，TE 必须检查 `accepted[j]`。按后端统计拒绝次数，记录批次、原请求下标和拒绝原因。`K_NOT_SUPPORTED` 仍可继续选路，[已受理后的建链失败](#建链失败后的自动回退)遵循独立的回退条件。

| 初次提交的最终结果 | 调用方可观察的结果 |
| --- | --- |
| 全部请求均因队列满被拒绝，没有遗留访问 | `TransferAsync` 返回 `K_TRY_AGAIN`，输出无效批次和空编号列表。`TransferSync` 的 `callStatus` 返回该错误，`tasks` 为空 |
| 部分操作已受理，其他项因队列满被拒绝 | `TransferAsync` 返回 `K_OK`，每项都有编号。被拒项立即记录为 `FAILED`，错误为 `K_TRY_AGAIN`。同步调用等已受理项终结后按输入顺序返回 |

例如 RDMA 接管第 0 项，第 1 项因队列满被拒绝。`Wait(batchId, requestIds[1], 0)` 立即返回 `K_TRY_AGAIN`。若第 0 项仍在执行，`Wait(batchId, 0)` 返回 `K_PENDING`。即使 UB 和 TCP 可用，TE 也不自动改投第 1 项。调用方可以单独重交确认未受理的第 1 项，不能整批重交。若第 0 项随后建链失败且符合回退条件，改投 UB 时也遇到队列满，TE 在第 0 项记录 `K_TRY_AGAIN`，不继续尝试 TCP。

##### 请求与资源解析

TE 用 `Request.source`、`targetId`、`targetOffset` 和可选的 `location` 解析两端并固定登记版本。`Query` 和 `Submit` 按批次和下标调用 `GetRequest`，借用同一请求、可空的本地登记及目标描述。`READ` 从目标读取到发起方缓冲，`WRITE` 从发起方缓冲写到目标。下表按执行节点列出数据方向。

| 传输场景 | 执行方及本步方向 | `source` | `target` |
| --- | --- | --- | --- |
| 远端 DDR 到本地 DDR | 接收方 `READ` | 本机 DDR | 导入的远端 DDR |
| 远端 DRAM 到本地 HBM | 接收方 `READ` | 本机 HBM | 导入的远端 DRAM |
| 本地 HBM 写到远端 HBM | 发送方 `WRITE` | 本机 HBM | 导入的远端 HBM |
| SDK 同机直写本地文件 | SDK `WRITE` | SDK 发送缓冲 | Worker 提供、SDK 可直接访问的文件成员 |
| SDK 跨机写入私有文件 | SDK `WRITE`，随后 Worker `WRITE` | 第一步是 SDK 发送缓冲，第二步是 Worker 中转槽 | 第一步是 Worker 中转槽，第二步是文件成员 |
| 文件直接读入 GPU | 可直接打开文件的节点 `READ` | 本机 HBM | 文件成员 |
| 文件经主机内存读入 GPU | 本机先 `READ`，再 `WRITE` | 两步共用同一块 DRAM | 第一步是文件，第二步是 HBM |
| A 的私有 SSD 到 B 的 HBM | A 先 `READ`，再向 B `WRITE` | A 的中转 DRAM | 第一步是 A 的文件，第二步是 B 的 HBM |

内存直传时，`TransferExecutor` 将每项完整请求交给一个后端，后端自行决定分片大小、并行度及合批方式。多个请求可合并提交，结果仍按原下标归并。存储路径中，表中的多步表示数据依赖和各执行节点的访问范围。端到端请求由发起方统一结算，节点间传递获准的位置与剩余时长。`BatchID` 仅在本地有效。并行存储子任务的内部调度另行定义，同一对编号不能同时交给多个独立的后端执行。

[按片读入 HBM 的示例](#远端存储读取的分片与偏移)给出了文件绝对偏移、成员内偏移与设备缓冲偏移的换算。

##### 选路与调度

内存直传时，`TransferExecutor` 调用内部函数 `SelectRoute`。TE 在初始化时为各场景排好已启用的后端，顺序见[概要设计](概要设计.md#如何选择可执行的路径)。两端均支持 UB 和 RDMA 时，跨机 DDR [首次读取](概要设计.md#首次传输选路与单边读写)先查 RDMA。

1. **匹配。** TE 根据调用方提交的实际地址和已授权的目标范围匹配可互通的后端。未登记的普通 DDR 只匹配同机 SHM 或普通 TCP。多步路径要求宿主已提供可用的中转区，并逐步检查相邻两端能否通过同一个后端搬运。
2. **按序查询。** 从候选列表跳过两端不匹配的实现，依次调用 `Transport::Query(batchId, id)`。后端通过 `GetRequest` 核验方向、地址、对齐、长度和可达性。选路阶段不建链、不预留额度。
3. **选中即停止。** 第一个 `K_OK` 确定本次尝试使用的后端。`K_NOT_SUPPORTED` 继续查下一项，`K_NOT_READY` 按[查询契约](Transport详细设计.md#query-只读判断候选区间)处理。参数、权限或登记失效错误直接返回。全部不支持时返回 `K_NOT_SUPPORTED`。
4. **执行。** TE 按实际选中的实例分组。首次使用时调用 `AllocateBatch`，再调用 `Submit`。后端接管后按目标描述建立或复用连接、准备访问并发起读写。TE 通过 `GetTransferStatus` 查询终态，按单项决定是否可以发布结果。

| 请求组合 | 执行方式 | 后端状态维护方 |
| --- | --- | --- |
| 本地内存与已发布内存 | 回环、同机共享或网络传输 | 内存传输后端维护设备注册和连接 |
| 本地文件与 HBM | 设备存储直读，或有界主机中转 | 存储后端维护打开的文件及队列，设备后端报告最后一次写入 |
| 远端私有 SSD 与 HBM | 提供方读盘、传输到接收方、按需拷入固定目标 | 双方分别持有读盘、发送、接收及设备访问凭据 |
| 共享存储与本地内存 | 通过当前节点的存储客户端访问 | 存储后端维护本地文件注册和授权 |

内存直传中，选中的后端建链失败时，TE 按[建链失败后的自动回退](#建链失败后的自动回退)逐项处理。只有选中下一条路径后才开始对应的建链。TE 不更换业务位置或查询副本目录。

**优先级归 TE 管理。** `core/route.cpp` 保存固定顺序。未列入顺序的新内存后端在已列出的候选之后按插件名升序尝试。所有候选仍须满足登记、介质和可达性要求。注册顺序、连接是否已建立、排队长度和历史吞吐都不改变顺序。后端自行选择网卡和设备通道。

[选路示例](#内存选路示例)给出候选遍历逻辑和[连接复用过程](#复用已有连接的读取)。多步操作的执行边界见[文件写入](#sdk-写入-worker-管理的文件)与[有界流水线](#有界流水线)。

#### UC2 至 UC3 的终态处理

```mermaid
sequenceDiagram
    participant E as TransferEngine
    participant X as TransferExecutor
    participant T as Transport
    participant R as BatchID::Record
    E->>R: Wait 读取所选结果
    R-->>E: 等待到期仍在途，K_PENDING
    X->>T: Advance 查询 GetTransferStatus
    alt 查询失败或结果为空
        X->>X: 保留引用，报告故障或继续推进
    else 建链失败且确认没有投递
        X->>X: 检查取消和截止点，复核原范围
        X->>T: 仅向下一个合法实例提交原下标
    else 取得稳定 Completion
        X->>X: 核对归属并解除本项访问引用
        X->>R: 一次发布状态和错误，唤醒等待者
    end
    opt 无后续提交、已接管项全部交接且并发调用已退出
        X->>T: 各成功建批实例分别 FreeBatch
    end
```

图中 `Transport` 表示每次调用所选的实例。已接管的同一下标不能再次投给原实例。查新与控制交互见 [ControlPlane](ControlPlane详细设计.md)。

#### 完成与故障处理

##### 调用状态与单项终态

| 调用 | 返回值及判断方法 |
| --- | --- |
| `TransferSync(requests)` | 返回 `TransferResult`。先检查 `callStatus` 是否受理，再按输入顺序检查 `tasks[i]`。`overall` 表示整批最终结果 |
| `TransferAsync(requests, batchId, requestIds)` | 返回受理状态。`K_OK` 包含部分受理，须继续查询各项结果 |
| `Wait(batchId, requestId, timeoutUs)` | 直接返回该项的 `Status`，不受其他项影响 |
| `Wait(batchId, timeoutUs)` | 直接返回整批 `Status`。等待所有项终结后才报告整批成败 |
| `CancelTransfer(batchId, requestId)` | 返回取消请求的受理状态，仍须用 `Wait` 确认最终结果 |

**结果交付。** TE 只向发起方交付结果。跨机私有文件代写时，持盘方 TE 确认文件步骤并回传。NVMe-oF 直写时，发起方可从存储后端取得完成状态。业务通知与发布由宿主负责。

**成功与可见性。** 每项成功表示 `Request::length` 指定的全部数据已按约定交付并可见。单项终态保证该项不再访问两端资源。失败时业务不得使用部分数据，也不能假定目标未改变。后端的 `Completion::bytes` 和 `effect` 仅用于内部核验、重试判断和诊断。

空批次、无效引擎及批内无顺序保证的冲突写入在受理前拒绝。整批拒绝不保留访问。同步返回非成功的 `callStatus` 和空 `tasks`。异步不产生可用标识。已受理批次中，单项越界、过期、权限不足或路径不可用按项报告，其余独立请求继续执行。

下表描述执行器维护的单项状态。同步结果在 `TransferTaskStatus::state` 中使用对应的 `TransferState` 枚举，例如 `kCompleted`。异步 `Wait` 直接返回 `Status`。尚未结束时，有限等待到期返回 `K_PENDING`。成功返回 `K_OK`，执行超时返回 `K_TRANSFER_TIMEOUT`，已确认取消沿用 `K_RPC_CANCELLED`，其余终态保留具体错误码。
| 状态 | 含义 | 后续访问两端资源的可能性 |
| --- | --- | --- |
| `INITIAL` | 受理过程中的初始状态，查询不返回此状态的单项 | 尚未提交 |
| `PENDING` | 排队、执行中或正在确认访问结束 | 可能 |
| `INVALID` | 该项校验未通过，未发起访问 | 否 |
| `COMPLETED` | 所需字节已交付并满足可见性条件 | 否 |
| `CANCELED` | 取消已完成 | 否 |
| `TIMEOUT` | 请求的微秒预算已用尽且访问已结束 | 否 |
| `FAILED` | 执行失败且访问已结束 | 否 |

**整批结果的汇总规则。** 等待只读取已发布结果。若仍有未终结项，立即查询或有限等待到期返回 `K_PENDING`，已失败项可按编号单独查看。全部终结后，全成功返回 `K_OK`。有失败时按 `FAILED > TIMEOUT > CANCELED > INVALID` 选择最高类别，同级选原输入下标最小的一项，返回它的原始 `Status`。完成顺序和错误码数值不参与排序。同步的 `overall` 采用相同的终态规则。

例如，下标 0、1、2 依次为 `TIMEOUT`、`FAILED / K_IO_ERROR`、`FAILED / K_TRY_AGAIN`。即使第 2 项最先报错，全批也返回第 1 项的 `K_IO_ERROR`。整批错误只代表选中的一项，不能据此重交整批。

| 当前状态 | 触发条件 | 后续状态 | 对引用的影响 |
| --- | --- | --- | --- |
| `INITIAL` | 单项校验拒绝 | `INVALID` | 不产生该项的数据访问 |
| `INITIAL` | 已保留执行所需的引用，进入待查新或可提交状态 | `PENDING` | 待查新的项保留本地范围和段引用，复核目标后才取得目标访问引用 |
| `PENDING` | 等待到期，或已要求停止但仍可能访问 | `PENDING` | 保留仍在使用的范围 |
| `PENDING` | 确认本项全部访问已结束并确定结果 | `COMPLETED`、`FAILED`、`CANCELED` 或 `TIMEOUT` | 只结束这一项的访问，不决定对象能否回收 |
| 任一终态 | 再次查询或收到重复事件 | 原终态 | 不重复释放引用或累计字节 |

**终态以访问结束为前提。** 校验失败的请求从 `INITIAL` 进入 `INVALID`。取得访问引用后进入 `PENDING`。即使已发现错误或收到取消请求，TE 也须确认该项不会再访问调用方的两端范围，才能报告终态。涉及宿主提供的中转区时，同样须确认访问结束。

**查新中的项由执行器结算。** 提交前需要刷新远端描述时，执行器在受理返回前记录 `PENDING`，保留本地范围、段引用和原截止点。只从 `ResolveMemory` 的成功返回获得两端描述。取消、单项到期或引擎停止受理时，先移除本项的等待并阻止迟到响应触发投递。若尚未交给后端且已排除并发投递，执行器直接按停止原因结算，不能等待一个不存在的后端结果。若投递已抢先完成，则按接管结果推进。共享查新中的其他项各自裁决。

**复用由所有者判断。** 仍有访问时保留业务资源。无效标识、等待调用失败或取消受理均不能证明传输已结束。Worker 或应用回收空间前还须核对其他请求、业务引用、授权、视图和外部消费流。池内复用可保留底层大块登记。

**读取与并发。** 执行器在同一批次内串行发布状态和对应错误。等待到期前最后一次检查若已观察到完成，就返回真实结果。等待不会消费结果，先等一项再等整批或反过来均可。同一批次的 `Wait` 和 `CancelTransfer` 由调用方串行调用，包括经不同副本发起的调用。不同批次可并发推进。

##### 超时与取消

[异步等待时序](详细设计.md#等待超时与迟到完成uc3)展示了从一次有限等待到再次取得结果的过程。

以两项异步读取为例。推理进程 B 分别从内存和 SSD 读取一页数据，写入不同的 HBM 页。若整批等待返回 `K_PENDING`，逐项查询确认内存项成功、SSD 项仍在途，B 可以先使用内存项的结果，但必须保留 SSD 项的目标页，保留 `BatchID` 和对应的 `RequestID` 继续查询。持盘方 A 继续固定 SSD 源区间，直至确认本项访问结束。即使此时已决定淘汰，A 也要等旧授权失效且所有访问与业务引用结束后，才能用保留的原分配调用 `storage.Free(allocation)`。若算子要求两页同时就绪，B 须等两项都成功并校验版本后再交给算子。

`Request::timeoutUs` 限定单项传输的执行时间，单位为微秒，默认 0 表示该项不限时。`TransferSync` 与 `TransferAsync` 共用此规则。TE 受理批次时用本地单调时钟记录统一起点，各项独立计时。排队、注册、建链、分片、传输、中转和重试共用该项预算。跨进程只传递剩余时长，发起方继续执行原时限。Python 拒绝负的单项时限。语言绑定和后端转换时间单位时均须检查整数溢出。

TE 在派发前扣除已用时间。有限预算耗尽时停止派发该项的新操作，不能向后端传 0 重新发起不限时的操作。Transport 接管后按剩余预算判定完成与超时。若最终操作在时限内已确认完成，TE 稍后通过 `GetTransferStatus` 读取时保留原结果。若操作到期仍在执行，TE 尝试取消。访问尚未结束时该项保持 `PENDING`，确认结束后报告 `TIMEOUT`。其他项独立推进。

`TransferSync(requests)` 在内部调用异步提交流程并等待本批结果。同步和异步使用相同的选路规则、Transport 和单项超时处理。每项按自己的 `Request::timeoutUs` 执行。所有项进入终态且本批对两端的访问均已结束后，同步调用返回。

调用线程需要限制等待时间时，使用 `TransferAsync` 提交，再调用 `Wait`。例如，`req.timeoutUs = 5000` 为该项设置 5000 微秒的执行预算，`te.Wait(batchId, 2000)` 从本次等待开始最多等 2000 微秒。等待与查询均不重置单项预算。

| `Wait` 的 `timeoutUs` | 等待行为 |
| --- | --- |
| `-1`（默认） | 等待所选请求全部进入终态 |
| `0` | 立即查询。若所选范围尚未全部终结，返回 `K_PENDING` |
| 正数 | 按指定微秒数等待。到期仍未结束则返回 `K_PENDING`，不取消传输 |
| 小于 `-1` | 参数非法，返回 `K_INVALID` |

**超时裁决。** 以单项预算 5000 μs 为例。若 Transport 在 4900 μs 时已确认完整可见且访问结束，TE 到 5100 μs 才取回结果，该项仍为 `K_OK`。若到期仍在访问，直到 5200 μs 才确认停止，则此后交付 `K_TRANSFER_TIMEOUT`。仅本次等待到期不会触发上述停止流程。`K_PENDING` 与 `K_TRANSFER_TIMEOUT` 是本接口约定的状态码，前者专用于等待范围还未结束的情况。

**显式取消。** 调用 `CancelTransfer(batchId, requestId)` 请求停止单项。TE 核对编号，再按当前尝试调用后端。重复请求只能产生一次终态。

| 条件 | 取消请求的返回值 | 传输结果 |
| --- | --- | --- |
| TE 在投递前阻止该项 | `K_OK` | 确认无遗留访问后发布取消终态 |
| Transport 接受取消请求 | `K_OK` | 通过 `GetTransferStatus` 取得最终结果。若操作抢先完成，保留真实结果 |
| 已投递且不支持独立取消 | `K_NOT_SUPPORTED` | 原操作按原时限继续执行，不能为此拆除共享连接 |

调用方通过 `Wait(batchId, requestId)` 确认终态。只收到取消回执、连接断开或设备报错时，仍须保持相关范围有效。

##### 建链失败后的自动回退

适用于已通过 `Submit` 受理、首次数据投递前建链失败的内存操作。一次握手可能服务多个操作，后端按批次及原下标分别确认结果，TE 对每项独立判断。

1. **结束原尝试。** 后端将本项移出待投递队列，确认本次尝试从未投递任何数据分片，迟到的握手事件也无法再触发访问。通过 [`GetTransferStatus`](Transport详细设计.md#gettransferstatus-读取终态) 提供稳定的建链失败结果。TE 收到这条记录前不启动替代路径。单项请求在回退期间保持 `PENDING`。
2. **核验切换条件。** TE 核对建链失败状态、`UNCHANGED` 和 0 字节，复核两端实例、登记代次、地址范围、方向、权限和交付要求。任一位置失效或授权不足时直接返回对应错误。取消、传输时限到期或重试额度耗尽后停止派发。仅 `Wait` 到期不改变传输决策。
3. **继续固定顺序。** TE 从本实例下一个已启用的候选继续 `Query`，跳过本项已失败的路径。选中后按需建批，用原批次和下标提交完整请求，沿用原截止点。没有合规候选时保留建链错误，不能用后续查询的 `K_NOT_SUPPORTED` 覆盖它。
4. **交付一次结果。** 替代路径成功后，发起方收到该项成功，逻辑字节只计一次。按批次和下标记录原后端、底层错误、后续后端与最终结果，分别统计建链失败、回退尝试和成功次数。日志不记录访问凭据。

例如，RDMA 已受理一次跨机 DDR 写入，握手失败时原请求的 5,000 微秒预算已消耗 1,200 微秒。TE 确认可回退后查询 UB。若选路与准备再用 300 微秒，则 UB 按 `GetDeadline` 折算的剩余预算最多为 3,500 微秒。`Request::timeoutUs` 仍为 5,000。若 RDMA 已下发任一分片或写入影响未知，禁止通过本规则重投。

##### 重试与回收

失败处理遵守原请求时限和重试预算。未接管且无副作用的项中，`K_NOT_SUPPORTED` 可继续选路，提交队列满返回的 `K_TRY_AGAIN` 直接交给调用方。内存直传中，TE 自动换路仅限首次投递前满足上述条件的建链失败。已经投递的读取由宿主核对源版本，确认稳定后才可另行提交新请求。若原读取仍可能写入接收区，新请求使用独立目标，或等原访问排空。原范围保留到确认访问结束。对固定 HBM 地址，重试在私有区完成后也要先确认旧访问停止，才能写回。未知结果的写入由持有业务写入编号的宿主协调。

![异步等待超时后，独立目标可先交付，旧目标仍需等待访问结束](../figures/lifetime.png)

**区分写入影响与访问是否结束。** 对已投递的写入，先判断后端是否可能继续访问两端资源，再决定何时向调用方交付结果。

| 已知事实 | 后端和 TE 的处理 | 调用方可见结果 |
| --- | --- | --- |
| 已停止访问，按约定完整交付且可见 | 发布成功 | `K_OK` |
| 已停止访问，故障后无法确定目标中哪些字节被改写 | `Completion::effect` 记录 `UNKNOWN`，保留原始错误，禁止自动重放 | 返回原始单项错误。业务不得发布该目标或使用部分数据 |
| 无法确认访问已停止 | Transport 隔离受影响的资源并跟踪迟到事件，TE 保留在途记录和登记引用。不得仅因时间经过而交付终态 | 立即查询或等待到期返回 `K_PENDING`。宿主保持原分配有效 |

单次等待到期本身不表示后端故障。发生故障或单项到期后仍未收到终态时，TE 记录未结束的时长，Transport 记录故障和仍在等待的完成事件。两者用批次序号、下标和后端名关联日志和指标，限频报告异常。迟到事件只解除对应尝试的引用，不能覆盖已发布的结果。对文件而言，持久化和业务发布另行确认。

#### 启动与退出

`Initialize` 完成前准备进度资源和候选顺序，失败时不接收批次。`Finalize` 关闭新提交和换路，已在 `Submit` 中的调用须先明确接管结果。后端收到 `Drain` 后仍可查询，执行器收齐终态并配对释放各实例批次。无法确认访问结束时沿用[异常隔离](详细设计.md#实例隔离与退出)。调用线程退出不会销毁仍在使用的执行状态。

### 4.4 模块依赖图

```mermaid
flowchart LR
    E["TransferEngine"] --> X["TransferExecutor"]
    X -->|解析和刷新| S["SegmentManager"]
    X -->|调用| F["SelectRoute"]
    F -->|Query| T["Transport"]
    X -->|Submit 与状态查询| T
    X --> R["BatchID::Record"]
    E -->|等待| R
```

### 4.5 关键数据结构

本篇描述 **1 个执行类、2 个内部结构体**。状态直接使用公开的 `TransferState` 枚举，结果使用 `TransferTaskStatus` 和 `Status`。下表是内部记录的字段定义，字段按原下标直接关联，每项不再分配独立的身份对象。

| 所属 | 字段与类型 | 一致性与有效期 |
| --- | --- | --- |
| `TransferExecutor` | 候选实例的有序引用、活跃批次集合、未决下标 | TE 持有后端实例，执行器在终态交接前保留工作引用 |
| `Batch` | `vector<Request>`、逐项 `steady_clock::time_point` | 受理时复制请求及其定位信息。载荷借用。不限时为 `time_point::max()` |
| `Batch` | 各项的本地与目标 `shared_ptr<const BufferDesc>` 或授权文件描述、当前后端、取消标志 | 访问引用与登记保护配对。仅未登记普通发起端 DDR 允许缺少本地描述 |
| `Batch` | 每实例的建批状态、`shared_ptr<void>` 私有槽、调用中计数 | 槽位由 TE 装配时分配，插件通过 `SetBatchData` 保存其具体类型。最后一次调用退出后才清空 |
| `BatchID::Record` | 所属实例、`vector<TransferTaskStatus>`、未决计数、整批结果与等待条件 | TE 创建查询句柄并向执行端保留可写记录。对外只读，状态与错误同时发布 |

#### 执行记录与查询记录的基数

| 记录 | 关联键及规模 | 写入方与读取条件 |
| --- | --- | --- |
| `Batch` 中的请求与期限 | 每个原下标一项，`RequestID` 在同一批次内有效 | 受理前建立。后端通过 `GetRequest` 在受保护的调用期间读取 |
| `Batch` 中的后端私有数据 | 每个参与后端一槽。同一后端的多次提交共用该槽 | `AllocateBatch` 创建，最后一次后端访问退出后由 `FreeBatch` 释放 |
| `BatchID::Record` 中的结果 | 每个原下标一个 `TransferTaskStatus`，整批共用一份汇总结果 | 执行器按原下标结算一次。等待单项只观察该项，等待整批须观察全部项 |
| `BatchID::Record` 中的 `Batch *active` | 一条不拥有执行记录的关联 | 访问执行数据前须先保证其存活。解除关联后只允许查询已发布结果 |

表中列出逻辑关联。容器布局、并发访问和解除关联的具体同步方式须同时满足[线程与并发](#线程与并发)的约束。

#### 通过 BatchID 取得登记和结果

`BatchID` 的公开用法不变。执行器在 TE 内部创建句柄，与 `Transport` 基类各自通过[私有友元声明](详细设计.md#完整接口声明)访问记录。具体后端只调用受保护的访问器。

1. `TransferExecutor::Submit` 创建执行记录 `Batch`。它持有可写的 `shared_ptr<BatchID::Record>`。交给应用的 `BatchID::record_` 只读，指向同一记录。整批拒绝时不交付句柄。
2. `Record` 中的 `Batch *active` 是非拥有指针。执行器先固定 `Batch` 的地址，设置此指针后才向后端发起调用。`GetRequest` 和 `GetDeadline` 经 `active` 按原下标直接索引，`GetBatchData` 再按当前实例 `slot_` 取私有记录。请求路径无需查全局表，也无需反解地址。
3. 执行器在进入后端前持有执行引用。派生类仅在契约允许的调用窗口内借用这些访问器，异步工作另存必要字段。用户等待只读 `Record` 中的结果，不读 `active`。
4. 不再允许提交、所有受理项已交接且相关调用已退出后，逐实例调用 `FreeBatch`。最后一轮清理退出后清空 `active`，再释放 `Batch`。此后保留句柄只延长结果寿命。不存在两个记录相互强持有的情况。

进程内记录不持久化。TE 重建后不得把旧编号交给新实例，宿主按原业务请求判断是否可以重新发起。

#### 批内关联与乱序完成

`TransferExecutor` 用 `BatchID` 定位批次，用 `RequestID` 直接索引原请求，记录当前接管它的 Transport 实例。执行器在同一项上串行裁决受理、取消、换路和最终结算。设备事件编号、分片与合批成员的关联由插件自行维护。

| 阶段 | 执行器的处理 |
| --- | --- |
| 提交前 | 固定两端描述和登记代次，保存资源引用，记录待提交实例。`Query` 无需该实例已建批 |
| 接管确认 | `Submit` 返回后按 `ids[j]` 写入 `accepted[j]` 的决定。只有已接管的项进入查询集合。后端若提前完成，先把终态保存在自身记录中 |
| 非阻塞查询 | 只查当前实例尚未结算的项。查询成功但结果为空时继续推进。查询调用失败时保留在途引用并按故障范围处置 |
| 终态交接 | 核对原下标、当前实例及受理状态。只有一名处理者可以提交本次结果，重复读到相同结果无副作用 |
| 安全换路 | 原后端已确认未投递且访问结束后，按[回退规则](#建链失败后的自动回退)继续后续候选，沿用原始下标与截止点。执行器不向同一实例重复派发已接管的同一项 |

**混合批次示例。** 批次 B 有 6 项，UB 最初接管 0、4，HIXL 接管 1、3，RDMA 接管 5。2 被 UB 拒绝。下表给出一种合法顺序。

| 事件 | TE 与后端状态 |
| --- | --- |
| UB 首次建批并提交 `[0, 2, 4]` | `AllocateBatch(B, 6)` 只调用一次。`accepted[1]` 为 `K_TRY_AGAIN`，TE 直接记录 2 的错误。UB 只保留 0、4 的任务 |
| UB 4、0 先后完成 | 两项按原下标独立结算。UB 可归还已安全结束的发送通道，保留本批私有记录 |
| RDMA 5 建链失败，满足换路条件 | TE 调用 `UB.Submit(B, [5], accepted)` 追加请求。UB 组织新的投递组，不向已经封口的发送组追加 WR |
| RDMA 上另一线程迟到返回 5 的旧结果 | 当前归属为 UB，忽略旧快照。UB 上的 5 仍在途 |
| HIXL 1、3 共用的原生任务结束 | 插件保存两个成员的结果。TE 先查 3 再查 1 也能取得各自的终态 |
| UB 5 成功且所有相关调用退出 | TE 向三个已成功建批的实例分别调用一次 `FreeBatch`。单项 5 可查到成功，整批仍反映 2 的拒绝 |

#### 线程与并发

同一实例支持并发提交、查询和取消，插件负责其内部的线程安全。TE 不持全局锁等待后端。插件在发布任务给设备或工作线程前建立任务关联，设备回调只更新私有状态。TE 在受理决定明确后主动推进，应用无需持续调用 `Wait`。同批的用户侧等待与取消仍由调用方串行发起。

| 并发事件 | 必须维持的条件 |
| --- | --- |
| 登记与注销 | 停止接纳新访问和取得在途引用须有确定先后。先取得引用的操作纳入排空范围 |
| 等待到期与完成 | 发布终态时同时发布对应的 `Status`。等待返回前核对所选范围的最新状态，避免遗漏已发布的完成。到期不触发取消 |
| 取消与原生完成 | 确保同一尝试只结算一次，迟到事件不得命中新尝试，已确定的终态不被覆盖 |
| 销毁 `BatchID` 与后台工作 | 每份副本只释放自己的查询引用。最后一份副本销毁也不取消操作，TE 持有执行引用直到操作结束 |

### 4.6 组件接口设计

执行器为主库内部实现。以下内部声明位于 `datasystem::v2`。`BatchID` 由 TE 内部的执行器在受理时创建。选择函数的 C++17 定义见[内存选路示例](#内存选路示例)。

```cpp
/**
 * @brief Select eligible transports and track each accepted request until completion.
 */
class TransferExecutor {
public:
    /**
     * @brief Admit a request batch and assign the identifiers used for later queries.
     * @param[in] requests Immutable input ranges for this submission.
     * @param[out] batchId Shared query handle. Invalid on rejection.
     * @param[out] requestIds Input indices in order. Empty on rejection.
     * @return Acceptance status, including partial acceptance as K_OK.
     */
    Status Submit(const std::vector<Request> &requests, BatchID &batchId,
                  std::vector<RequestID> &requestIds);

    /**
     * @brief Advance one request without blocking and publish its result in the batch record.
     * @param[in] batchId Live batch held by the progress loop.
     * @param[in] id Original index with work to advance.
     */
    void Advance(const BatchID &batchId, RequestID id);

    /**
     * @brief Request cancellation of one item without publishing a terminal result.
     * @param[in] batchId Batch owned by this engine.
     * @param[in] id Original input index within this batch.
     * @return Cancellation acceptance only. Check the result separately.
     */
    Status RequestCancel(const BatchID &batchId, RequestID id);
};
```

| 交接 | 输入与输出 | 调用规则 |
| --- | --- | --- |
| `TransferEngine → Submit` | 请求数组与两个出参 | 就绪项在调用线程提交，异步查新交给进度线程。只有整批拒绝时没有查询记录 |
| `TransferExecutor → SegmentManager` | [`ResolveMemory`](SegmentManager详细设计.md#46-组件接口设计) 交付稳定描述和查新标记 | 仅在要求远端查新时等异步结果。命中登记占位直接逐项报告 |
| `TransferExecutor → Transport` | [后端批次接口](Transport详细设计.md#51-调用接口) 读取原请求并交接终态 | 未接管项不查询。设备回调不直接写入用户结果 |
| `TransferEngine → RequestCancel` | 按所属批次和原下标请求取消 | 受理与终态分离，取消和进度由执行器协调 |

## 5. 对外接口

### 5.1 调用接口

| 调用方与时机 | 接口与输入 | 输出与并发约束 |
| --- | --- | --- |
| TE 同步或异步入口，每批一次 | `Submit(requests, batchId, requestIds)` 输入原始请求列表 | 返回受理 `Status`。成功才交付共享句柄与原下标。首次投递在调用线程发起，不等待数据搬运 |
| 推进线程，按未决项重复调用 | `Advance(batchId, id)` 定位本次执行的原下标 | 返回 `void`，通过结果记录交付进度。并发推进与取消不得重复结算 |
| TE 收到单项取消请求时 | `RequestCancel(batchId, id)` 指定批次和原下标 | `Status` 仅说明取消请求的处理结果。与完成并发时仍以已发布的单项终态为准 |

执行器只供 TE 内部使用。应用通过 [TransferEngine 公开声明](详细设计.md#transferengine-公开声明) 提交、等待和取消。下例中 `requests` 至少包含一项，调用方跨函数持有缓冲、批次及编号。

```cpp
BatchID batchId;
std::vector<RequestID> requestIds;
Status status = te.TransferAsync(requests, batchId, requestIds);
if (status.IsOk()) {
    Status first = te.Wait(batchId, requestIds.front(), 0);
    // A pending item still owns its ranges. Always account for the other items.
    Status all = te.Wait(batchId);
    Observe(first, all);
}
```

`Observe` 表示调用方处理两个查询结果。等待时限与单项时限的边界见[超时与取消](#超时与取消)。

### 5.2 部署与初始化参数

复用 `TransferEngine::Config` 中 `transports` 对应的实际启动集合。优先级在初始化时确定。`Request::timeoutUs` 以微秒表示，默认 0 不限时。`Wait` 默认 -1 等待结束，0 立即查询。用户无法通过等待延长执行预算。

### 5.3 环境变量

执行器没有独立环境变量。后端的队列和设备配置由对应实现解释。

## 6. 约束与风险

### 6.1 约束

每项同时只允许一个接管实例，未经访问结束确认的范围不能复用。禁止在进度线程等待队列、控制 RPC 或设备。批次关闭与最后一次提交互斥。

### 6.2 性能与资源上限

**稳态热路径。** 设批次有 N 项、候选后端上限为 K、实际触及 B 个实例。不含登记查找和后端分片时，首次选路最坏检查 N × K 个候选，首个可行结果即停止。按原下标分组需 O(N) 空间。每批每个成功建批的实例只分配一个私有槽，插件自有记录另计。

| 影响点 | 控制方法 | 观测 |
| --- | --- | --- |
| 多项同一后端 | 按实例合并就绪下标，禁止每项建批或在调用线程等硬件 | 每批建批次数、Submit 次数和每次项数 |
| 稀疏未决项 | 只轮转未完成下标，避免重复扫描已完成的大批请求 | 每轮查询数、终态至用户可见的间隔 |
| 局部队列耗尽 | 不等待空位，不用跨协议重试掩盖拒绝 | 按实例记录队列拒绝、回退和建链失败 |

### 6.3 风险与诊断

| 故障 | 影响与 DFX 处置 | 恢复判据 |
| --- | --- | --- |
| 迟到的原后端结果 | 检查批次、下标和当前实例，丢弃已失效的结果 | 新实例结果只结算一次 |
| 查询失败 | 记录后端与下标，保持在途，禁止把调用失败转成数据已停止 | 取得稳定终态或确认可靠隔离 |
| 进度与退出竞争 | 停止新调度，保留未交接结果、槽和引用 | 所有调用退出后释放一次 |

复用 [TE 追踪和指标](详细设计.md#追踪与日志)。按内部批次序号、原下标、后端定位，禁止记录载荷及凭据。

## 7. 落地步骤

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | TE 提交入口与执行器 | 受理、稳定选路与按后端分组 | 模拟 Transport、已解析登记及可控队列 | IT1 的稀疏下标和部分拒绝符合预期，拒绝项无补交 |
| P0 | 执行器与等待方 | 逐项推进、等待、取消和整批结算 | 可控时钟、可重复查询的完成记录 | IT2 乱序结算与句柄释放无泄漏，等待到期不取消传输 |
| 后端联调 | 执行器和设备插件 | 安全回退与排空诊断 | 原生完成状态与故障注入环境 | IT3 验证回退前提，未决访问受保护，排空后私有槽释放 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `transfer_executor_test.cpp` | 受理与结算 | 整批拒绝、全部受理、部分拒绝、所有项均因队列满被拒与同级错误乱序完成 | 整批拒绝或全部因队列满而未受理时，输出无效批次和空编号列表。部分受理保留全部编号，同级错误按最小原下标汇总，重复查询不改变结果 | 覆盖调用与单项两层返回及汇总顺序 |
| `transfer_executor_test.cpp` | 查新与取消竞争 | 截止点计算溢出，查新分别与取消、到期和停机交错 | 无迟到提交，未投递项不查询后端结果。已接管项仍等待真实访问结束 | 覆盖投递前后两种竞争结果 |
| `transfer_executor_test.cpp` | 批次回收 | 两个后端同时借用批次，以稀疏下标取请求，延迟最后一次 `FreeBatch` | 交接完成前访问有效，回收后仍能查询结果，设备资源与登记引用已释放 | 不同后端的两种退出顺序与句柄先后释放 |
| `route_test.cpp` | 候选与回退 | 交换插件发现顺序，模拟末片不支持、队列满、建链失败 | 固定优先级不变，不完整路径不入选。队列满不换路，只有符合回退条件的建链失败可再选路 | 首选、跳过、终止、耗尽及合规回退分支 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 1、2 | 将下标 0、2、4 交给同一后端，其余项由另一个后端处理 | 拒绝中间一项，让 4 先于 0 完成 | 下标 2 可查到 `K_TRY_AGAIN` 且不换路，0、4 可独立完成 |
| IT2 | UC2，目标 2 | 复制批次句柄，分别等待单项和整批 | 令等待先到期，交错取消、真实完成与句柄销毁 | 等待不触发取消，取消受理不能代替终态。最后一个查询句柄释放后仍完成后台交接和回收 |
| IT3 | UC3，目标 1、4 | 模拟两个候选后端，注入首次建链失败 | 首选后端分别报告未投递和影响未知 | 只有前者满足全部条件时才换路，接收端不重复写入 |

### 8.3 性能与恢复验证

同一设备、拓扑和请求分布下，对照单项、同后端批次和混合批次。区分首笔与稳态，按[端到端时延口径](详细设计.md#83-性能与恢复验证)记录均值、P99、P99.99、PMax。停用慢后端后检查其他实例继续结算，恢复后没有迟到结果覆盖、重复上报或未释放的私有槽。

## 附录 A 选路与路径示例

### 内存选路示例

<details>
<summary>内存直传的 SelectRoute 实现示例（C++17）</summary>

下例在 `datasystem::v2` 中使用 `Transport`。`MemoryOrder` 在初始化时生成各场景的顺序。请求到达后，TE 按此顺序保留两端匹配且已完成必要登记准备的实例，排除本次尝试已确认不可用的后端。TE 持有实例。成功时，调用方通过 `ordered[selected].get()` 取得后端引用。下标仅在本次候选列表中有效，不能作为后端标识跨列表复用。失败时 `selected` 等于 `ordered.size()`，调用方不访问列表。后端返回 `K_NOT_READY` 时，此处已没有可补充的本地登记信息，继续查询其他候选。若无后端可用，保留就绪错误。

```cpp
#include "datasystem/transfer_engine/core/route.h"

#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"
#include "datasystem/transfer_engine/transport/transport.h"

namespace datasystem::v2 {

/**
 * @brief Build the preference order once per scenario at initialization.
 * @param[in] enabled Names of successfully started memory transports.
 * @param[in] sameHost Whether both ends are on the same host.
 * @param[in] ascendHbm Whether either end uses Ascend HBM.
 * @return Enabled names in lookup order.
 */
std::vector<std::string> MemoryOrder(std::set<std::string> enabled, bool sameHost, bool ascendHbm)
{
    std::vector<std::string> order;
    auto take = [&](const std::string &name) {
        if (enabled.erase(name)) {
            order.emplace_back(name);
        }
    };
    if (ascendHbm) {
        take("hixl");
    }
    if (sameHost) {
        take("shm");
        take("ub");
        take("rdma");
    } else {
        enabled.erase("shm");
        take("rdma");
        take("ub");
    }
    take("tcp");
    order.insert(order.end(), enabled.begin(), enabled.end());
    return order;
}

/**
 * @brief Select a backend for one validated memory operation.
 * @param[in] batchId Valid execution batch owned by this engine.
 * @param[in] id Original request index with validated ranges and permissions.
 * @param[in] ordered Eligible backends in the fixed order for this scenario.
 * @param[out] selected Index into ordered on success, ordered.size() on failure.
 * @return K_OK on selection, or the reason no backend was selected.
 */
Status SelectRoute(const BatchID &batchId, RequestID id,
                   const std::vector<std::reference_wrapper<Transport>> &ordered,
                   size_t &selected)
{
    selected = ordered.size();
    Status pending = Status::OK();
    for (size_t i = 0; i < ordered.size(); ++i) {
        Status status = ordered[i].get().Query(batchId, id);
        if (status.IsOk()) {
            selected = i;
            return status;
        }
        if (status.GetCode() == K_NOT_READY) {
            pending = status;
        } else if (status.GetCode() != K_NOT_SUPPORTED) {
            return status;
        }
    }
    return pending.IsOk() ? Status(K_NOT_SUPPORTED, "No eligible memory transport") : pending;
}

}  // namespace datasystem::v2
```

</details>

### 复用已有连接的读取

沿用[UB 接入示例](概要设计.md#ub-接入示例)。A、B 的跨机候选只有 UB 和 TCP。B 再次读取 A 的 64 MiB 数据到已登记的 DDR 缓冲 `ddr1`。UB 仍可执行整项操作，且上次建立的连接与登记仍有效。

```mermaid
sequenceDiagram
    participant App as B 端应用
    participant TE as B 端 TE
    participant UB as B 端 UB 后端
    participant Dev as UB 设备
    App->>TE: TransferSync 提交 READ
    TE->>TE: 匹配两端描述，校验访问范围
    TE->>UB: Query(B, 0)
    UB-->>TE: K_OK，可执行完整的 64 MiB 读取
    TE->>TE: 选中 UB，跳过 TCP
    TE->>UB: AllocateBatch(B, 1)
    UB-->>TE: K_OK
    TE->>UB: Submit(B, [0], accepted)
    UB-->>TE: 已受理
    UB->>UB: 复用有效连接和远端导入句柄
    UB->>Dev: 投递单边 READ
    Dev-->>UB: 数据已写入 ddr1
    TE->>UB: GetTransferStatus(B, 0, out)
    UB-->>TE: 访问结束，64 MiB 已可见
    TE->>TE: 记录结果
    TE->>UB: FreeBatch(B)
    TE-->>App: 本项成功
```

**`Submit` 返回受理成功时，设备可能仍在写入。** TE 主动调用 `GetTransferStatus` 取回结果。只有后端确认访问已结束、全部字节已在目标位置可见，TE 才把这项读取标记为成功。

### 远端存储读取的分片与偏移

**远端 SSD 读入本地 HBM 的第一片。** 沿用[概要设计的回读示例](概要设计.md#从远端-ssd-按范围读入-hbm)，B 提交一项 `READ`，按 `Location` 选定文件，从文件内 12 MiB 处读取 64 MiB，对应成员 7 内偏移 8 MiB。A 将这项读取按 1 MiB 分片。若 A 使用中转缓冲起点，B 的目标页从已登记缓冲起点开始，第一片在 A 上的两个操作如下。表中偏移按各自描述起点计算。

| 步骤 | `opcode` | 本地缓冲与偏移 | 目标与偏移 | 依赖 |
| --- | --- | --- | --- | --- |
| A 读盘 | `READ` | A 的中转 DRAM，0 | 成员 7，8 MiB | 文件授权和中转槽均有效 |
| A 向 B 发送 | `WRITE` | 同一个中转槽，0 | B 的 HBM，0 | 读盘已完成，网络可访问该缓冲和目标 |

成员 7 的 `baseOffset` 为 4 MiB。第一片从文件内 12 MiB 处读出。第二片的成员内偏移为 9 MiB，文件内偏移为 13 MiB，HBM 偏移为 1 MiB。是否使用相同中转槽取决于前一次发送是否已停止访问该槽。调用者只看到原来的一个请求。两步各传 1 MiB，第一片只贡献 1 MiB 逻辑进度。

### SDK 写入 Worker 管理的文件

[同一个 Set 请求](概要设计.md#set-写入-ssd)的 `targetId` 始终指向 Worker，`targetOffset = 12 MiB`。文件窗口从 4 MiB 开始，授权区间从文件内 12 MiB 开始。两条路径的文件操作均使用成员内偏移 8 MiB。

1. **直写。** SDK TE 根据已核验的同机身份、文件系统映射和权限确认 SDK 进程可访问同一文件。以发送区的 `BufferDesc` 和 SDK TE 根据授权位置解析的 `FileDesc` 查询 POSIX 或 io_uring 后端。选中后在 SDK 进程按受控映射打开并复核文件实例，直接以发送缓冲为源执行写入。此路径无 Worker 中转槽。文件权限无法受控、源内存不可直接访问或文件不可见时，排除该路径。
2. **代写。** 对跨机私有文件，SDK TE 和 Worker TE 分别核对网络与文件步骤。Worker 预留已登记的接收区间，Worker TE 向 SDK TE 返回限于本片的写授权。SDK TE 传输数据并通知就绪。Worker TE 确认本片可见后，用该区间的地址向文件提交 `WRITE`。文件写入结束后 Worker 才能复用该区间。两端通过请求、尝试和分片位置关联通知，重复或迟到通知不得触发重复写入。
3. **完成。** 直写由 SDK 文件后端报告，代写由 Worker TE 确认文件步骤结果并回传。SDK TE 确认所有片写入、可见且已结束访问，才把原始请求标为 `kCompleted`。网络完成、单片完成及排队成功均不能替代这一确认。结果不明的写入不能切换路径重放。

直写只在存储服务或可信执行环境能够约束写入并确认撤权与排空时启用。Worker 不能只凭 SDK 连接断开或授权到期就复用区间。上层提交、超时和结果检查与[内存请求](#调用状态与单项终态)一致，SDK 无需提供路径参数或中转地址。

### 有界流水线

跨机私有文件读写时，需要中转的一侧由宿主准备、登记并持有实际缓冲。仅登记内存并不表示允许 TE 将该内存用作中转区。TE 只在宿主为本次传输提供的范围内调度分片，上一阶段写入可见后再提交下一阶段。宿主须确认最后一次相关访问结束才能复用区间，释放整块内存前先解除登记。Transport 只在本步获准的范围内执行读写。

- 单一路径、单个范围可以直接提交。多阶段请求按宿主交付的中转窗口组织各步操作，复用后端向量 I/O 能力。两个相邻步骤共用中转区时，在上一步执行前校验同一块实际缓冲区能被两个后端按相应方向访问。
- 跨机 SSD 读取使用宿主交付的有限中转窗口。读盘、网络和设备后端分别管理自己的任务容量及设备队列。TE 按步骤依赖和已交付的中转区提交，依据各后端的受理与完成结果推进，不跨后端预留队列槽。
- 独立项完成并满足终态条件后可以单独报告。宿主保证层组或多页对象完整后再交付。多项合并在同一物理操作内时，取消一项不能提前释放仍被其他项使用的范围。
- TE 汇总已确认的逻辑字节。多阶段拷贝、对齐扩读和重试的实际字节单独计入路径指标。

以 1 MiB 分片、4 个槽为例，64 MiB 的读取只需在 A 同时保留至多 4 MiB 的读盘中转数据。若 B 也需主机中转，另计至多 4 MiB 接收区。最终 HBM、校验与设备私有内存单独核算。B 的接收槽用尽时，A 暂停新读盘。窗口大小是示例值，实际并发受节点总预算约束。
