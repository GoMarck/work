# TCP Transport 详细设计

| 属性 | 内容 |
| --- | --- |
| 创建 / 修改 | 2026-12-30 / 2026-12-30 |
| 阶段 | P0 主机内存与回环验证。DataSystem 现网 TCP 路径按整体切换计划演进 |
| 前置 | [TE 总体设计](详细设计.md) · [执行器](TransferExecutor详细设计.md) · [Transport 接口契约](Transport详细设计.md) |

## 1. 需求背景与目标

没有专用网络设备时，两端仍需通过统一的 TE 接口传输主机数据。TCP Transport 接收发起方原始 DDR 缓冲，使用 libzmq 的 TCP 传输承载请求、数据分片和结束确认。插件负责任务关联、流量控制、双端访问和可见性。消息入队成功后仍须等待协议完成。

| 序号 | [概要目标](概要设计.md#21-设计目标与问题映射) | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 未登记普通 DDR 可直接发起读写。目标仍须登记并授权 | P0 |
| 2 | 多个入口复用协议实现 | SDK 写入和 Worker 写回共用同一组读写、确认和错误规则 | 集成验证 |
| 5 | 独立接入 | 仅安装 CPU 基础能力可完成跨进程读写，无需厂商运行库 | P0 |

本文将公共 Transport 契约落实到 TCP 后端。**第 4 章的私有类型、帧格式与确认时序为内部设计草案**，用于验证双端可实现性。具体线格式和失联时的排空证明仍需两端联调确认。

## 2. 需求边界

### 2.1 关键概念

| 概念 | 含义与作用域 |
| --- | --- |
| 数据连接 | 由两端 TCP Transport 管理，绑定对端实例及已授权的会话。与 `OpenSegment` 的控制通道分开 |
| 传输帧 | 由一条 ZeroMQ 消息承载，含固定格式的头部及可选的二进制载荷。大请求可拆成多条有界消息 |
| 完成确认 | 远端报告本项对其登记范围的访问已结束。发起方还须核实本地访问结束及目的端可见性 |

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
    class H,A,L,E,S,C,X,P,T,IX,IS,IU normal
    class IT focus
```

深色标出 **TCP**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

发起端将 TE 已解析的请求关联到连接上的操作，两端分别管理本地字节进度和访问引用。提供端核对目标登记后执行本地读写。两端均无需应用配对调用收发接口。

### 2.3 协作方职责

| 方向 | 模块 | 交接 |
| --- | --- | --- |
| 上游 | `SegmentManager` | 提供本地登记、有效访问方向和代次，发布 TCP 数据服务的可达信息。撤销时停止新访问 |
| 上游 | `TransferExecutor` | 按固定顺序选路，分派原下标，收取稳定结果并决定是否满足回退条件 |
| 下游 | libzmq 与对端 `TCPTransport` | libzmq 处理 TCP 字节流和消息排队，插件在授权会话上推进请求、数据及完成确认 |
| 协作方 | 宿主 | 持有原缓冲和对象引用，决定业务发布和重试。后端不管理缓存空间和对象版本 |

## 3. 典型使用场景（UseCase）

### 3.1 同一调用接口覆盖双向传输

```mermaid
flowchart LR
    C["SDK 或独立应用"] -->|WRITE 写出原始 DDR| T["TCP Transport"]
    T -->|READ 填入本地 DDR| C
```

| 调用 | 前置条件 | 成功 | 失败 |
| --- | --- | --- | --- |
| SDK 向 Worker 写对象 | 源可读，目标位于获准写入的 Worker 登记内 | 对端完整可见、本项访问结束，SDK 才能请求发布 | 队列满交给调用方。写入影响未知时不能盲目重交 |
| SDK 主动读取 | Worker 已授权读取，SDK 目标可写 | 接收区完整可见，提供方已结束该项读取 | 中途断连时不能交付部分数据 |
| Worker 为 Get 写回 | SDK 提供已登记的接收范围和容量 | Worker 以发起方身份执行同样的 `WRITE` | 等待到期不解除任一端的在途引用 |

### 3.2 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | SDK、Worker | 写入与可见性 | 1、2 | 4.3 写入与确认 | IT1 |
| UC2 | 独立应用 | 接收完整数据 | 5 | 4.3 读取与消息接收 | IT2 |
| UC3 | 两端宿主 | 失联后不提前交付 | 2 | 4.3 断连、注销与退出 | IT3 |

## 4. 方案设计

### 4.1 类图

```mermaid
classDiagram
    Transport <|-- TCPTransport
    TCPTransport *-- TcpConnection : 按会话复用
    TCPTransport *-- TcpRegion : 本地登记
    TCPTransport ..> TcpBatch : 基类私有槽
    TcpBatch *-- TcpTask : 原请求下标
    TcpConnection o-- TcpTask : 正在推进
    TcpConnection ..> TcpFrame : 消息编解码
    TcpFrame --> FrameKind
    TcpTask --> TcpPhase
    TcpTask ..> Completion : 最终结果
```

每个后端实例拥有独立的登记、连接及推进资源。批内下标只在发起方批次内有效，连接上使用本连接的序号区分并行操作。

### 4.2 开发视图

模块声明见 [`tcp_transport.h`](../api/transfer_engine/transport/tcp/tcp_transport.h)。覆盖的接口遵循 [`transport.h`](../api/transfer_engine/transport/transport.h) 的入参、出参与完成约定。

`transfer_engine/transport/tcp/tcp_transport.h` 声明后端及私有记录，`tcp_transport.cpp` 负责实例装配和插件导出。帧编解码和事件循环可分别实现，共同构建为 `libtransport_tcp.so`。TE 主库不依赖 TCP 报文类型，TCP 数据通道不借用 DataSystem 的业务 RPC 方法。

**实现边界。** [libzmq](详细设计.md#91-基础依赖与链接边界) 私有静态链接进本插件。开发者只在实现内部使用 C API。`TCPTransport` 保持原有名称和 `Transport` 契约。两端需要支持同一 ZeroMQ 消息协议及 TE 帧版本，普通裸 TCP 服务不能直接作为数据对端。P2P 描述交换独立使用 [Linux Socket](ControlPlane详细设计.md#p2p-控制报文)。

| 对象 | 使用约定 |
| --- | --- |
| 发起端 | 每条 `TcpConnection` 的 DEALER 只连接选定的一个对端，避免将不同目标按轮询分发。绑定授权会话、提供方实例和连接代次 |
| 提供端 | ROUTER 按路由标识返回响应，路由标识只用于回送。每次操作还要校验会话、登记代次、权限与完整范围 |
| 线程 | DEALER 和 ROUTER 都由各自的事件循环线程独占。并发 `Submit` 只交接任务，`GetTransferStatus` 只读快照。其他线程不得共享操作同一 Socket |
| 排队与连接 | 发起端设置 `ZMQ_IMMEDIATE=1`，提供端设置 `ZMQ_ROUTER_MANDATORY=1`，使用有界高水位与非阻塞收发。发起端设置 `ZMQ_RECONNECT_IVL=-1` 禁用自动重连，失效后由插件重建会话并核验代次 |

Socket 和队列的行为遵循 [libzmq 的线程约束](https://libzmq.readthedocs.io/en/latest/zmq_socket.html)与[选项定义](https://libzmq.readthedocs.io/en/latest/zmq_setsockopt.html)。`zmq_connect` 返回不代表协商完成，不能用入队结果证明远端已收到数据。

### 4.3 关键交互

#### 初始化、登记和接管

1. `Start` 准备数据服务、事件循环和本实例的有界任务容量。中途失败逆序释放已取得资源，报告原错。`RegisterBuffer` 为可访问的本地主机范围建立 `TcpRegion`，导出数据端可达信息和访问依据，保留对端权限上限。
2. `Query` 使用 `GetRequest` 核对完整范围、方向和主机可访问性。发起方缓冲未登记时，只接受与所有登记和占位均无交集的普通 DDR。无法直接访问的 HBM 排除本路径。此阶段不建链、不占容量。
3. `Submit` 在任务槽内保存实际地址、长度、方向、已核验的对端信息和 `GetDeadline` 返回的截止点。按原下标交付受理决定后，事件循环独立推进。有效连接可复用。首次建链只合并兼容的会话，等待同一连接的任务各自计时。

**接管与背压。** `Submit` 在接管前同时保留任务槽、结果位置和本地队列额度。额度不足时该项直接返回 `K_TRY_AGAIN`，没有后续发送。接管后遇到 `ZMQ_DONTWAIT` 的 `EAGAIN`，仅在原任务和原截止时间内等待可写，不重新提交请求或换路。多部分消息只提交了部分内容时，在同一 Socket 上保留当前发送位置，禁止从消息起点盲目重发。无法确认影响时停用旧连接并隔离。

#### UC1 写入与确认

```mermaid
sequenceDiagram
    participant E as TransferExecutor
    participant A as 发起方 TCPTransport
    participant C as TcpConnection
    participant B as 提供方 TCPTransport
    participant R as TcpRegion
    E->>A: Submit 将 WRITE 放入 TcpBatch
    A-->>E: accepted 按项返回
    A->>C: 绑定 TcpTask 和连接内序号
    opt 尚无可复用连接
        C->>B: 建链并核实对端实例和会话
        B-->>C: 数据连接就绪
    end
    C->>B: REQUEST 传方向、目标、代次和长度
    Note over C,B: libzmq 接收入队，任务仍在途
    B->>R: 校验权限、范围和代次并取得访问引用
    alt 目标合法
        loop 未收齐全部载荷
            C->>B: DATA 传序号、相对偏移和本帧载荷
            B->>R: 核验消息和分片偏移后写入目标
        end
        B->>R: 确认写入可见，结束本项访问
        B-->>C: FINISH 成功及已确认长度
    else 请求不合法
        B-->>C: FINISH 原错误，禁止访问目标
    end
    C->>C: 同时核对 FINISH 和本地载荷引用
    C-->>A: 确认双方已停止访问，保存 Completion
    E->>A: GetTransferStatus
    A-->>E: 返回稳定结果
```

发起方可在请求帧后连续发送数据，提供方只在验证目标后才允许载荷进入目标区间。若拒绝已携带后续载荷的请求，提供方按帧边界排除对应字节或停用该连接，不能把剩余载荷解释成下一条请求。发起方停止本项发送并确认两端均已结束访问后交付错误。

#### UC2 读取与消息接收

```mermaid
sequenceDiagram
    participant A as 发起方 TCPTransport
    participant C as TcpConnection
    participant B as 提供方 TCPTransport
    participant R as TcpRegion
    A->>C: 提交 READ 对应的 TcpTask
    C->>B: REQUEST 请求已授权的范围
    B->>R: 验证并固定读取范围
    loop 每个数据帧
        B-->>C: DATA 携带范围内有序分片
        C->>C: 验证 DATA 消息，拷入本项 source 的对应位置
    end
    B->>R: 确认不再借用源缓冲，释放本项引用
    B-->>C: FINISH 确认读取结束
    C-->>A: 核对总长度、确认本地可见并保存结果
```

libzmq 在内部处理 TCP 短读写。`TcpConnection` 以消息为单位推进。ROUTER 先处理路由信封，再按 `TcpFrame` 校验头部、分片长度及实际收到的消息部分。使用 `zmq_msg_recv` 接收并核验完整载荷，再拷入获准目标范围。消息缓冲由插件按 libzmq 的规则释放。首版不承诺接收零拷贝。

同一 Socket 内按消息边界调度任务，不交叉拼接不同任务的多部分消息。按连接序号定位 `TcpTask`，核验本项下一期望偏移。先检查 `offset <= length`，再检查 `payloadBytes <= length - offset`，拒绝重叠、跳跃、超长和未知序号。未取得完整确认的任务不阻塞其他已就绪任务的结果读取。

**载荷和消息的生命周期。** [发送成功](https://libzmq.readthedocs.io/en/latest/zmq_send.html)只意味着消息进入本地队列。使用 [`zmq_msg_init_data`](https://libzmq.readthedocs.io/en/latest/zmq_msg_init_data.html) 避免发送侧额外拷贝时，每个分片在发送前保留独立的借用引用。释放回调可在任意线程到达，只归还该引用并通知推进线程，不释放用户内存、不独自发布终态。发送失败时也要正确关闭未交付的消息。

- `WRITE` 发起方须同时取得对端的 `FINISH` 和本地最后一份载荷借用已归还的证据，才能判定成功。
- `READ` 提供方确认不再访问源区后才发送成功 `FINISH`。发起方还要验证所有分片已覆盖并写入本地目的区间。回调、确认、超时三者的顺序不能改变最终访问边界。

#### UC3 断连、注销与退出

```mermaid
flowchart TD
    A["TcpConnection 失效"] --> B{"TcpTask 的请求或数据已进入消息队列？"}
    B -->|未发出| C["移除待发送工作，确认没有残留载荷借用"]
    C --> D["仅实际建链失败才报告 K_CONNECT_FAILED"]
    B -->|已发出或无法确认| E["停用旧连接，隔离受影响任务及登记引用"]
    E --> F{"两端访问已结束或可靠隔离？"}
    F -->|否| G["保持在途，记录故障并继续收尾"]
    G --> F
    F -->|是| H["保留原错，按已确认的影响生成 Completion"]
```

`FINISH` 丢失后，即使本地套接字已经关闭，仍可能存在对端正在处理的工作。必须取得对端结束或可靠隔离的证据，才能结束原任务。证据不足时保留在途状态并通知 TE。有限时限的请求要求后端能在到期时停止新投递，并在有限时间内停止旧访问或完成可靠隔离。**部署无法提供这一保证时，须在接管前对该项返回 `K_NOT_SUPPORTED`。** 故障期间不能把断链、重连或等待超时当成排空证明。

注销与提供方取引用相互排斥，旧 `TcpRegion` 停止接收新访问，在使用期间返回 `K_NOT_READY`。`Drain` 非阻塞停止受理，保留未决项的收发与状态查询。批次释放、登记解除、调用退出后，`Finalize` 在后台等待事件线程按归属关闭各自 Socket、归还消息引用并结束本实例的上下文。`ZMQ_LINGER` 只约束消息收尾，不证明对端已停止访问。TE 在后台执行最后一步。

### 4.4 模块依赖图

```mermaid
flowchart LR
    S["SegmentManager"] -->|登记与权限| T["TCPTransport"]
    E["TransferExecutor"] -->|批次和下标| T
    T --> C["TcpConnection"]
    C --> Z["libzmq · DEALER"]
    Z <-->|TCP 消息| Y["libzmq · ROUTER"]
    Y --> P["对端 TCPTransport"]
    P --> R["提供方 TcpRegion"]
```

### 4.5 关键数据结构

**内部方案共 8 个核心类型，2 个类、4 个结构体、2 个枚举。** `BatchID`、`RequestID`、`Request::OpCode`、`Completion` 和 `Status` 复用 TE 与 Transport 的定义。

| 类型 | 关键状态 | 持有方与失效条件 |
| --- | --- | --- |
| `class TCPTransport` | 受理开关、任务容量、连接表、登记表、事件循环 | TE 每实例创建，`Finalize` 成功后销毁 |
| `class TcpConnection` | 对端实例、授权会话、本次连接标识、路由信息、消息收发进度及序号到任务的关联 | 后端持有。连接失效后旧序号不得绑定到新任务 |
| `struct TcpRegion` | 本地基址、长度、代次、方向上限和活动引用 | 提供方登记时建立，停用并排空后移除 |
| `struct TcpBatch` | 本实例的按原下标定位的任务槽 | `AllocateBatch` 建立，`FreeBatch` 释放 |
| `struct TcpTask` | 连接内序号、方向、两端范围、截止点、字节进度、载荷借用计数、结束确认、阶段、可选终态 | 发起端保存至结果交接，提供端保留执行本项的本地记录 |
| `struct TcpFrame` | 版本、帧类型、连接内序号、载荷长度及分类型字段 | 编解码期间有效，字段含义见下表 |
| `enum class FrameKind` | `REQUEST`、`DATA`、`FINISH` | 同一连接双端依约解释 |
| `enum class TcpPhase` | `CONNECTING`、`TRANSFERRING`、`WAITING_CONFIRM`、`ISOLATED`、`DONE` | 逐项更新，进入 `DONE` 后重复查询结果不变 |

#### 私有帧的逻辑字段

| 类型 | 分类型字段 | 验证 |
| --- | --- | --- |
| `REQUEST` | 操作方向、提供方登记代次、目标发布地址、总字节数、可选剩余微秒数 | 会话须匹配提供方实例。按目标地址及代次解析当前范围，0 长度拒绝。有限预算耗尽不再发起 |
| `DATA` | 本项相对字节偏移、载荷 | 连接与任务匹配，当前方向允许传入，偏移和长度均在已批准范围内 |
| `FINISH` | 执行状态码、可确认字节数、目的端影响 | 确认远端该项访问已结束。发起方结合本地状态判定最终结果，失败不允许当作成功 |

每条消息首个业务部分承载二进制头，`DATA` 另带一个二进制载荷部分。ROUTER 的路由信封在业务部分之外。帧头以版本区分编码。跨进程按约定宽度和字节序编码，拒绝未知必需语义和无法表示的长度。禁止直接复制 C++ 对象、传递进程内 `BatchID` 或把 `SegmentID` 用作对端资源句柄。本地批次只在发起方通过 `GetBatchData` 关联。连接内序号仅供 TCP 数据通道使用，与其他后端无关。

#### 并发与恢复

| 当前阶段 | 事件和执行者 | 后续阶段 |
| --- | --- | --- |
| `CONNECTING` | 事件循环取得已授权连接，复核登记和剩余预算 | `TRANSFERRING`。建链失败且确认无迟到访问时直接进入 `DONE` |
| `TRANSFERRING` | 处理请求或载荷，完整收发后等待对端结束 | `WAITING_CONFIRM`。对端提前拒绝时停止发送并核对结束条件 |
| `WAITING_CONFIRM` | 收取 `FINISH`，核对状态、字节和两端访问 | 满足结束条件才进入 `DONE` |
| 任一在途阶段 | 断连或超时，旧访问尚未确认结束 | `ISOLATED`，取得结束证据后再转 `DONE` |
| `DONE` | 查询已发布的 `Completion` | 只读，等批次统一释放 |

同一任务由所属连接的推进线程串行处理就绪、超时和停止事件，其他线程只能提交意图或读取快照。事件循环推进当前连接，不在全局登记锁内收发。`Submit` 返回前建立任务关联。插件在终态字段完整写入后发布就绪标记，`GetTransferStatus` 只读取一致快照。进入隔离时不得释放仍可能被访问的区间。重启后不恢复旧连接、授权或任务序号。

### 4.6 组件接口设计

下列私有方法用于说明一次就绪事件如何推进。具体缓冲布局由实现决定。

```cpp
/// @param[in,out] connection Live connection owned by the event loop.
/// @param[out] frame Validated header of the current message on success.
/// @return K_OK for a complete header, K_NOT_READY if no input is available, or an error.
Status ReadHeader(TcpConnection &connection, TcpFrame &frame);

/// @param[in] frame Validated request header for the authenticated connection.
/// @param[out] out Local region pinned for this operation on success.
/// @return K_OK or the specific generation, permission or range error.
Status AcquireRegion(const TcpFrame &frame, std::shared_ptr<TcpRegion> &out);

/// @param[in,out] task Owned operation whose cursor is advanced by this event.
/// @param[in,out] connection Connection whose I/O state is updated.
/// @return K_OK for local progress, K_NOT_READY if blocked, or an I/O error.
Status Advance(TcpTask &task, TcpConnection &connection);
```

`ReadHeader` 与 `Advance` 为事件循环内部步骤，允许更新已持有的连接或任务进度。内部 `K_NOT_READY` 只表示等待后续 I/O 事件，不能据此拒绝已经接管的请求。`AcquireRegion` 在本地登记仍有效时取得访问引用，失败时不得触及目标数据。

## 5. 对外接口

### 5.1 调用接口

开发者实现 [Transport 标准接口](Transport详细设计.md) 的内存路径，文件接口沿用默认不支持。`AllocateBatch` 用 `SetBatchData` 安装 `TcpBatch`，受理及查询结果时用 `GetBatchData<TcpBatch>` 查原下标。`Query` 不访问批次私有数据。

| 接口 | 行为及结果 |
| --- | --- |
| `Query` | 只读核验主机地址、权限及整项可达性，不取连接或队列额度 |
| `Submit` | 逐项填写 `accepted`，未接管的队列满项返回 `K_TRY_AGAIN`。不等待网络或空闲额度，不后台补交 |
| `GetTransferStatus` | 快照查询成功返回 `K_OK`，在途时输出为空。确认结束后返回稳定 `Completion`。查询错误不能解除访问引用 |
| `Cancel` | 无法独立停止本项时返回 `K_NOT_SUPPORTED`。已受理的取消仍须查询实际终态 |
| `FreeBatch` | TE 已确认无新增提交、相关查询与取消已退出且全部结果已交接，方可回收记录 |

例如 `peer` 是 `OpenSegment` 返回的 `SegmentID`，`publishedAddr` 是对端授权读出的起始地址，`dst` 指向本进程 4096 字节的可写 DDR。调用方不需要组装 TCP 帧。

```cpp
Request read{Request::OpCode::READ, dst, peer, publishedAddr, 4096};
auto result = te.TransferSync({read});
```

检查 `result.callStatus` 成功后，再检查 `result.tasks[0].state == TransferState::kCompleted`。单项失败时整个目标不能作为完整结果使用。异步等待超时只代表本次等待结束。

### 5.2 部署与初始化参数

按 `DS_EXPORT_PLUGIN(TransportFactory, "tcp", TCPTransport, Auto())` 导出。空名单时按包内默认规则选择，显式名单仅启动所选实现。`Config::ip` 用于 P2P 控制入口，TCP 数据端可达信息由后端管理。首版不新增用户侧 TCP 调优配置。

### 5.3 环境变量

不增加环境变量。仅启用普通 TCP 的进程不依赖设备 SDK。

## 6. 约束与风险

### 6.1 约束

`WRITE` 以远端可见和双方访问结束为准，`READ` 还须确认本地目标完整可见。两端分别校验方向和注册代次。跨进程只传剩余时长，发起方始终按原始单调时钟截止点裁决。

### 6.2 性能与资源上限

**连接查询、消息排队、载荷拷贝和完成确认均在关键路径。** 复用有效会话可省去重复建链。单项长 L 字节、载荷上限 F 字节，用满分片时需要 `ceil(L / F)` 条数据消息，另有请求和结束确认。大对象重点核对发送借用、接收拷贝与内存带宽。小对象重点核对事件循环唤醒、排队和双端确认的尾时延。调用者可直接提供普通 DDR，TE 不申请业务中转池。

为每个连接设置有界收发队列和消息长度上限，另按任务及在途字节限制插件内存，不能仅靠消息条数约束大对象。接管前预留终态位置。分别统计连接复用率、入队拒绝、接管后 `EAGAIN`、在途字节峰值、载荷借用时长、确认耗时和端到端时延。

### 6.3 风险与诊断

| 故障 | 诊断依据 | 处理与恢复 |
| --- | --- | --- |
| 首次建链失败 | 实例、连接阶段、是否已经投递 | 确认未投递、无迟到访问才报告 `K_CONNECT_FAILED`、`UNCHANGED`、0 字节。回退由 TE 裁决 |
| 延迟、连接重置或确认丢失 | 连接标识、方向、已确认字节、最后阶段 | 无结束证据时保持在途。确认安全后写入影响仍未知则保留原错和 `UNKNOWN`，禁止重放 |
| 远端拒绝访问 | 代次、权限和边界检查结果 | 保留实际错误，禁止换路绕过。日志不得输出访问凭据 |
| 对端不可用且清理阻塞 | 受影响连接数、未决项、最后进度时间 | 隔离对应连接和登记引用并上报，其他连接继续推进，禁止伪造终态 |

## 7. 落地步骤

| 阶段 | 交付 | 完成判据 |
| --- | --- | --- |
| P0 | 两个独立进程完成登记、收发、确认和排空 | IT1、IT2 通过。默认主机环境无需设备 SDK |
| 故障验证 | 注入消息背压、乱序完成、失联和过期授权 | IT3 通过，未决风险可定位。独立验证不触发 DataSystem 现网路径切换 |

## 8. 测试方案

### 8.1 单元测试（UT）

在 `tests/ut/transfer_engine/tcp_transport_test.cpp` 构造多部分消息缺失、长度溢出、重复序号、路由不可达、旧连接迟到事件和权限拒绝。分别制造接管前额度不足和接管后 `EAGAIN`，确保只有前者返回 `K_TRY_AGAIN`。验证未受理的项不产生完成事件，重复查询不再次发送数据。

### 8.2 集成与系统测试（IT / ST）

| 测试 | 用例 | 操作与断言 |
| --- | --- | --- |
| IT1 | UC1 | 延迟对端确认，发起方发送结束后查询仍在途。交换释放回调与对端确认的先后顺序，确认二者均到齐才成功。核对全量内容和范围外保护字节 |
| IT2 | UC2 | 仅启用 TCP，读取到未登记 DDR。混合大小与稀疏原下标，消息背压恢复后核对逐项内容，其他任务独立完成 |
| IT3 | UC3 | 分别在建链前、写入中、写完未确认时断连。检查只有满足条件的建链故障可回退，其他故障无自动重放。旧连接迟到事件不能结算新任务 |

### 8.3 性能与恢复验证

在相同 CPU、链路、请求尺寸和并发度下，对照现有 TCP 路径和同等确认语义的原生 Socket 基线，记录数据尺寸、CPU 占用、额外拷贝次数、峰值内存以及端到端平均、P99、P99.99 和最大时延，分别观察连接冷启动与重复命中。压满队列后恢复读写，核对拒绝项没有后台补发，已完成项仅统计一次。对不能证明断连后两端排空的运行环境，验证有限时限请求在接管前明确拒绝。
