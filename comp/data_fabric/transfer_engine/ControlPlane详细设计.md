# ControlPlane 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，核对公开接口、协作流程与验收条件 |
| 阶段 | P0 独立及嵌入部署。P1 与设备后端联调 |
| 前置 | [TransferEngine 总体详细设计](详细设计.md) · [段的发布与授权](SegmentManager详细设计.md#发布与授权) |

## 1. 需求背景与目标

独立部署的访问方只持有对端控制地址，必须先取得获准访问的范围、权限和后端属性。嵌入 DataSystem 后，Worker 还需通过已认证会话向未监听控制端口的 SDK 写回数据。若每个数据协议各自处理这两种发现方式，段身份、超时和权限检查将分散在多条路径中。

`ControlPlane` 负责在授权范围内取得完整段描述。独立部署时使用 TE 的点对点控制服务，嵌入时使用宿主回调。一次成功打开后，常规传输直接复用已核验的描述。

| 序号 | 目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择数据协议 | 两种模式使用相同的 `OpenSegment`。交换描述期间数据建链、导入和投递次数均为零 | P0 |
| 2 | 接入 DataSystem | 复用已有会话，SDK 不为描述交换监听端口。Worker 仍可向 SDK 发起 WRITE | P0 |
| 5 | 独立接入与横向扩展 | 两个进程可直接换取描述，无需中心服务。同机多实例各自启动、关闭 | P0 起 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 含义 | 容易混淆的边界 |
| --- | --- | --- |
| `peer` | 访问方用于定位提供方 TE 的键 | P2P 使用控制地址，嵌入时由宿主解析。地址本身不证明身份 |
| `SegmentDescProvider` | 宿主提供的描述获取函数 | 只在嵌入模式使用，回调返回状态和整段编码。回调方不分配段句柄 |
| `ControlCall` | 一轮描述查询在本实例内的执行状态 | 同一次查询可服务多个请求。每个数据请求仍保留自己的截止点 |
| `SegmentSnapshot` | [SegmentManager 的只读快照](SegmentManager详细设计.md#45-关键数据结构) | 控制通道只交付其可发布部分的编码，接收侧核验后才建立索引 |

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
    class H,A,L,E,S,X,P,T,IX,IS,IT,IU normal
    class C focus
```

深色标出 **ControlPlane**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

`TransferEngine::Initialize` 准备本实例唯一的控制入口。`ControlPlane` 负责控制地址、模式分派、控制调用的等待与出错处理，以及停止接收新查询。第一次显式打开和按需查新共用 `Fetch`。传输中的有效命中、本地段访问和普通子分配均不进入控制面。

### 2.3 协作方职责

| 协作方 | 交给控制面的信息 | 从控制面取得的结果及后续责任 |
| --- | --- | --- |
| 上游 `TransferEngine` | 已解析的配置与宿主回调副本、初始化和退出信号 | 监听地址或启动错误。只在全部模块就绪后对外服务 |
| 上游访问方 `SegmentManager` | 需查询的 `peer`，在本地维护查询轮次并合并同段查询 | 收到授权编码，核验实例、版本、授权和登记范围，决定是否发布以及能否恢复等待项 |
| 下游提供方 `SegmentManager` | 认证和整段授权通过后响应本地导出请求 | 按发布版本复用整份编码。登记变更时更新版本 |
| 下游 P2P 控制服务或宿主 | 根据身份、会话与有效期决定是否交付 | P2P 管理自己的控制连接。嵌入模式由宿主管理 RPC、会话、对象版本与预留 |
| `TransferExecutor` 与 `Transport` | 通过段管理间接使用已核验描述 | 执行器重查和选路，后端按需建链、导入和搬运。控制面不推送用户数据 |

## 3. 典型使用场景（UseCase）

### 3.1 Worker 向没有独立控制端口的 SDK 写回

```mermaid
flowchart LR
    A[SDK] -->|经已认证会话交付描述| W[Worker]
    W -->|用会话键打开段| C[Worker TE 的 ControlPlane]
    C -->|调用宿主回调| W
```

SDK 登记接收内存后，将快照通过认证会话提前交给 Worker。Worker 收到 Get 的目标地址和长度时，先根据会话找到对应的 SDK，调用 `OpenSegment(sdkPeer, out)`。本地宿主回调可以直接交付该会话下的有效快照。Worker 取得句柄后再发起 WRITE。控制回调只交付描述。所选后端仍需独立确认数据路径可达，见 [TCP 建链和写入确认](TCP详细设计.md#uc1-写入与确认)。

两个 SDK 即使具有相同的本机 IP、端口占位值和数值地址，仍须分配不同的会话键。若某个 SDK 的快照不可用，Worker 向该项返回错误，不能尝试另一个 SDK 的描述。已登记大块内的新对象沿用同一份编码。新增大块时，先确认新快照已可取得，再交付新地址。

| 操作 | 前置条件 | 正常结果 | 失败时调用方的动作 |
| --- | --- | --- | --- |
| SDK 交付接收位置 | 接收区已登记，当前会话已取得描述 | Worker 可按会话查找该接收区 | 暂停交付新地址，保留尚在使用的旧接收区 |
| Worker 打开 SDK 的段 | 宿主能核验会话和整段权限 | 取得本 TE 有效的段句柄 | 不发起 WRITE，按原业务请求报告错误 |

### 3.2 独立 P2P 部署与按需刷新

```mermaid
flowchart LR
    A["提供方应用"] -->|初始化| P["提供方 ControlPlane"]
    B["访问方应用"] -->|打开段| C["访问方 ControlPlane"]
    C -->|描述查询| P
    P -->|授权快照| C
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 首次打开 | 提供方通过 TE 启动控制服务并交付 `GetLocalAddress()` 返回的实际地址，访问方用该地址打开段 | 取得完整授权描述，数据连接数和远端段导入次数不变 | 控制请求或核验失败，调用方不取得新段句柄 |
| 新增范围 | 提供方新增大块，访问方持有原段引用 | 有效范围直接使用，完全未命中的范围按刷新条件查询新版本 | 访问被拒绝时停止本次尝试，禁止用旧权限重试 |
| 控制超时或退出 | 一轮描述获取尚未完成 | 有效期内仅交付一次结果 | 停止等待，隔离迟到结果，防止其覆盖新一轮快照 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | 独立应用 | 首次打开对端段 | 1、5 | [从控制地址获取描述](#uc1-独立服务启动与首次打开)，不建立数据连接 | IT1 |
| UC2 | SDK、Worker | Get 写回 | 2 | [通过宿主会话交付](#uc2-通过宿主会话交付)，无需反向建立控制连接 | IT2 |
| UC3 | 已持有段的访问方 | 提供方新增大块 | 1、5 | [合并查新](#uc3uc4-查新与超时)，有效命中继续提交 | IT3 |
| UC4 | 两种模式的访问方 | 控制请求逾期或实例退出 | 1、2 | [停止与回滚](#停止与回滚)，迟到结果不发布 | IT4 |

## 4. 方案设计

### 4.1 类图

公开成员按 [`control_plane.h`](../api/transfer_engine/control_plane/control_plane.h) 的声明顺序排列。图中 `+` 表示 `public`。`SegmentDescProvider` 是 [TE 声明](详细设计.md#transferengine-公开声明)中的回调别名，签名为 `std::function<Status(const std::string &, int64_t, std::string &)>`。

```mermaid
classDiagram
    direction TB
    class ControlPlane {
        +Start() Status
        +Fetch(const std::string &peer, std::string &out) Status
        +Stop() void
    }
    class ControlCall {
        +std::string peer
        +std::chrono::steady_clock::time_point deadline
        +SegmentDescProvider provider
        +std::string payload
        +Status result
        +std::mutex mutex
        +std::condition_variable ready
        +CallState state
    }
    class CallState {
        <<enumeration>>
        WAITING
        FINISHED
        ABANDONED
    }
    TransferEngine *-- ControlPlane : 持有
    SegmentManager ..> ControlPlane : 查询描述
    ControlPlane ..> SegmentManager : 导出描述
    ControlPlane "1" o-- "0..*" ControlCall : 每轮查询
    ControlCall --> CallState
```

图中访问方与提供方各有独立的 `SegmentManager`。同一实例既能向外查询，也能响应本地导出。控制入口通过绑定的导出函数访问本地段管理。对端访问不会递归打开本地段。

### 4.2 开发视图

模块声明见 [`control_plane.h`](../api/transfer_engine/control_plane/control_plane.h)。

| 位置 | 内容与依赖 |
| --- | --- |
| `transfer_engine/control_plane/control_plane.h`、`control_plane.cpp` | 控制入口、P2P 服务与客户端、宿主回调适配、调用计时与停止。编入 `libtransfer_engine.so` |
| `transfer_engine/core/` | TE 编排启停。`SegmentManager` 持有授权状态与快照，负责发布和语义校验 |
| `include/datasystem/` | 复用 TE 公开声明中的 `Config`、`SegmentDescProvider` 和 `Status`。控制调用状态保留在库内 |
| SDK / Worker 适配代码 | 实现认证会话与 `peer` 的映射。TE 不引入宿主 RPC 类型 |

P2P 使用 Linux 原生 TCP Socket 和 [nlohmann_json](详细设计.md#91-基础依赖与链接边界)。沿用 DataSystem 的 `SocketControlServer` 和 `SocketControlClient` 的绑定、收发及停机机制，控制入口只处理授权段描述查询。`EMBEDDED` 由宿主通过 `SegmentDescProvider` 交付编码。两者共享段描述的内容校验，不要求启动 [TCP Transport](TCP详细设计.md)。

### 4.3 关键交互

#### 控制通道与描述交换

两种部署模式都使用 `OpenSegment(peer, out)`。每个实例选择一种控制通道，描述格式与校验规则相同。公开头文件无需依赖宿主的 RPC 类型。

| 模式 | 定位与交换 | 部署要求 |
| --- | --- | --- |
| `p2p` | 通过 `peer` 指定的控制地址向提供方请求授权描述 | 提供方初始化成功后通过 `GetLocalAddress()` 取得实际的 `ip:port`，由应用交给访问方 |
| `embedded` | 访问方将 `peer` 原样传给宿主的 `SegmentDescProvider`。提供方宿主用 `ExportSegmentDesc(out)` 取得快照，通过认证通道交付 | 宿主保证同一访问方 TE 内一个键唯一定位一个提供方 TE。可用 Worker 地址或绑定已认证 SDK 会话的标识，无需 SDK 监听独立控制端口 |

**整段交付。** `ExportSegmentDesc` 返回当前实例全部可发布登记的完整编码，按版本缓存。导出接口不按调用者、对象或操作方向裁剪。P2P 服务与嵌入模式复用同一份编码。宿主将字节串与提供方、已认证会话及授权有效期绑定，原样交付，禁止跨会话借用授权。每个登记的有效权限受 `Permission` 和资源约束限制。DataSystem 另行核对对象、版本、预留及获准的字节范围。

#### P2P 控制报文

控制连接只承担一次请求对应一次响应的段描述查询。首次打开或失效查新才发起查询。连接可复用，单条连接同一时刻只处理一轮请求。对同段请求的合并由 `SegmentManager` 完成。

| 层次 | 发送规则 | 接收规则 |
| --- | --- | --- |
| 帧边界 | 前缀为网络字节序的 4 字节无符号整数，值为后续 UTF-8 JSON 正文的字节数 | 先读齐前缀，再校验非零长度和本端控制报文上限，最后按声明长度读取。超限在分配正文前拒绝 |
| 请求 | 正文包含协议版本和段描述查询操作。身份与授权来自受信会话 | 核对版本、操作和访问主体，只在允许交付整段时导出。`peer` 地址本身不能授权 |
| 响应 | 正文包含协议版本和 `Status` 对应的错误码与原因。成功时附带完整的 `SegmentDesc` JSON 对象，失败时不带快照 | 校验外层状态后复用[快照校验](#快照内容与验证)。`Fetch` 仅向段管理交付已拆除控制封装的描述，错误时不交付部分结果 |

使用已有的编码缓存，把已校验的快照作为 JSON 对象嵌入响应，避免将整个快照再编码为转义字符串。二进制属性沿用 Base64，64 位位置按整数处理。控制消息不包含用户载荷，`EMBEDDED` 回调不接收 Socket 帧前缀或 RPC 封装。

连接建立、短读写、等待可读可写、解析和校验均扣减[本轮控制预算](#uc3uc4-查新与超时)。处理 `EINTR` 后重新核对截止点，遇到 `EAGAIN` 按剩余预算等待。截断、超限或超时使当前连接失效，禁止把剩余字节交给下一轮。只读查询仅在既有重试条件满足时重发。控制面不对外提供通用 RPC 方法注册接口。

#### UC1 独立服务启动与首次打开

```mermaid
sequenceDiagram
    participant A as 提供方 TransferEngine
    participant C as 提供方 ControlPlane
    participant S as 提供方 SegmentManager
    participant B as 访问方 SegmentManager
    participant D as 访问方 ControlPlane
    A->>C: Start()
    C->>C: 选择本机 IP，绑定动态端口
    alt 启动中任一阶段失败
        A->>C: Stop() 清理已启动入口
        A->>A: Initialize 返回原始错误
    else 全部就绪
        A->>A: GetLocalAddress()，应用交付地址
        B->>D: Fetch(peer, out)
        D->>C: 经控制连接请求授权描述
        alt 认证通过且允许交付整段
            C->>S: ExportSegmentDesc(out)
            S-->>C: 按发布版本取得编码
            C-->>D: 交付授权快照
            D-->>B: K_OK，输出完整编码
            B->>B: 验证快照并建立本地段引用
        else 拒绝授权
            C-->>D: 拒绝，未导出描述
            D-->>B: 原始错误，不产生段引用
        end
    end
```

控制连接只承担描述交换。首次访问数据时由选中的后端准备数据通道。成功取得编码后若内容校验失败，`OpenSegment` 仍须失败。

#### UC2 通过宿主会话交付

```mermaid
sequenceDiagram
    participant A as SDK TransferEngine
    participant H as 宿主会话
    participant W as Worker TransferEngine
    participant S as Worker SegmentManager
    participant C as Worker ControlPlane
    participant P as SegmentDescProvider
    A->>A: RegisterMemory，ExportSegmentDesc(out)
    A->>H: 经认证的会话交付快照
    H-->>A: 确认当前版本可用
    H->>W: 携带 sdkPeer 和本次接收位置
    W->>S: OpenSegment(sdkPeer, out)
    S->>C: 首次 Fetch(sdkPeer, out)
    C->>P: 调用回调，传入剩余微秒和独立输出
    P->>H: 按 sdkPeer 核对会话与授权
    H-->>P: 当前有效快照或错误
    P-->>C: Status
    C-->>S: 成功时交付完整编码
    alt 当前会话有效且校验通过
        S-->>W: SegmentID
        W->>W: 提交目标为该段的 WRITE
    else 失败
        S-->>W: 错误，禁止投递
    end
```

图中宿主包括 SDK 和 Worker 侧的适配逻辑。两端的嵌入式 TE 都在初始化前设置自己的回调。传输后的业务提交、完成通知和接收区复用见[总篇](详细设计.md)。

#### UC3、UC4 查新与超时

**控制调用的时限。** 首次打开或按需刷新时，每轮描述获取使用独立的内部预算，初值为 `10'000'000` 微秒。按单调时钟扣除排队、连接、交付、重试与校验时间。`OpenSegment` 无需传入时限。

- P2P 在确认旧控制连接失效时，可在本轮预算内重试一次只读查询。授权拒绝和校验失败直接返回。
- EMBEDDED 每轮只调用一次回调，传入剩余的正微秒数。回调可并发执行，调用时不持有段表锁。宿主遵守时限，失败时 TE 忽略输出并保留原错误。若回调逾期，TE 结束本轮等待，独立持有回调副本、输出缓冲及依赖直至返回，丢弃迟到结果。退出时停止新调用。

```mermaid
sequenceDiagram
    participant S as SegmentManager
    participant C as ControlPlane
    participant Q as ControlCall
    participant P as SegmentDescProvider
    S->>S: 复查快照，合并需查询的项
    S->>C: 控制任务 Fetch(peer, out)
    C->>Q: 建立 WAITING，记录截止点
    C->>P: 回调副本使用本轮独立缓冲
    alt 截止前完成且查询仍有效
        P-->>Q: 保存原始 Status 和输出
        Q->>Q: WAITING 转 FINISHED，唤醒等待者
        Q-->>C: 接收本轮结果
        C-->>S: 成功时交付编码，失败时返回原错
        S->>S: 复核轮次、授权和剩余时间
    else 控制调用逾期
        C->>Q: WAITING 转 ABANDONED
        C-->>S: 控制调用超时
        P-->>Q: 迟到回调返回，只释放本轮持有的状态
    end
```

`Fetch` 的等待发生在显式打开的调用路径或查新的控制任务上。`TransferAsync` 的提交线程不等待。查询发起时由段管理记录本轮起点，控制面在排队前建立调用状态。段管理在发布前复核从该起点累计的开销，编解码和校验不另起一轮预算。

同一轮的等待项按原请求时限分别退出。最后一项退出后停止无用查询，已进入宿主的调用仍须自行返回。`Wait` 超时返回 `K_PENDING` 不撤销请求，也不改变控制调用状态。合并、补查和关闭期间的行为见[段引用的关闭与刷新](SegmentManager详细设计.md#段引用的关闭与刷新)。

#### 停止与回滚

1. TE 退出时先关闭新调用入口。`Stop` 拒绝新的 `Fetch` 和入站查询，停止 P2P 监听或解除本实例的回调入口。宿主的通信服务由宿主关闭。
2. 停止向已失效的段记录交付结果。已进入本地导出的调用持有导出所需状态直至退出，随后才能销毁对应状态。
3. 仍在运行的外部回调只持有该轮的独立状态，不能访问已销毁的 TE 或调用方栈。回调迟到不得拖住 TE 退出。该规则同样适用于初始化失败后的清理。

### 4.4 模块依赖图

```mermaid
flowchart LR
    T[TransferEngine] -->|启动和停止| C[ControlPlane]
    S[访问方 SegmentManager] -->|Fetch| C
    C -->|P2P| R[提供方控制服务]
    R -->|核验后导出| M[提供方 SegmentManager]
    C -->|EMBEDDED| P[SegmentDescProvider]
    P --> H[宿主认证会话]
    H -->|取得已导出的描述| M
    M --> J[nlohmann_json]
    S --> J
```

P2P 和 EMBEDDED 二选一。宿主可以提前取得编码并在授权有效时复用，图中依赖不要求每次获取都同步访问提供方。

### 4.5 关键数据结构

模块内部定义 **1 个类、1 个结构体、1 个枚举**。`SegmentDescProvider` 是公开函数类型，`SegmentSnapshot` 和 `PeerSegment::queryEpoch` 属于段管理。底层通信适配不引入新的公开类型。

| 类型 | 关键成员与约束 | 生命周期 |
| --- | --- | --- |
| `ControlPlane` | 初始化后固定的模式、P2P 入口和本地导出函数或宿主回调、运行状态、在途调用集合 | 每个 TE 一个。退出后不接受新调用 |
| `ControlCall` | 对端键、单调时钟截止点、回调副本、独立输出、原始状态和完成同步 | 每轮一个。等待方及执行方各自持有共享引用，双方退出后释放 |
| `CallState` | `WAITING` 等待中，`FINISHED` 已交付成功或失败，`ABANDONED` 本轮已放弃 | 只能从等待态进入一种终态。迟到结果不能让调用重新生效 |

```cpp
/** @brief Track whether the caller is waiting, completed the call or abandoned it. */
enum class CallState { WAITING, FINISHED, ABANDONED };

/**
 * @brief Keep a control request and its completion state alive across a caller timeout.
 */
struct ControlCall {
    std::string peer;
    std::chrono::steady_clock::time_point deadline;
    SegmentDescProvider provider;  /**< Empty for a P2P call. */
    std::string payload;           /**< Written by the producer alone. */
    Status result;                 /**< Read only after FINISHED. */
    std::mutex mutex;
    std::condition_variable ready;
    CallState state = CallState::WAITING;
};
```

回调只写本轮独占的 `payload`。执行方完成后持锁检查状态与截止点，在仍可交付时写入 `result` 并通知等待方。逾期或退出时等待方只更新状态，不能并发读取或清空正在写入的缓冲。仅 `FINISHED` 且结果成功时允许移交编码。对同一时刻发生的超时与完成，在锁内用单调时钟判定，超出预算的结果一律丢弃。

#### 快照内容与验证

**内部格式。** TE 使用 `nlohmann_json` 编解码。应用只接触不透明字节串。分配记录、进程内对象、文件描述符、私有密钥、打开引用和 `SegmentID` 均不随描述交换。发布地址仅用于定位。

| 快照内容 | 解释与校验 |
| --- | --- |
| `formatVersion`、`instanceId`、`version` | 首版格式为 1。每个新建的提供方 TE 具有独立实例标识，同一进程内重建也须更换。发布版本随可见登记变化而更新，只在同一实例内比较 |
| 机器、设备与拓扑 | 结合平台和控制通道核验同机条件，无法确认时排除要求同机的路径 |
| `buffers` | 每块包含发布地址、长度、DRAM/HBM、设备归属、[NUMA 提示](Platform详细设计.md#主机内存的-numa-提示)、登记代次 `generation`、有效读写权限、可用后端及其导出属性。接收方恢复只读 `BufferDesc`，自行判断 `local`。池内业务子分配不改变发布版本 |
| 后端属性 | 按稳定后端名区分，以 Base64 编码可导出的二进制属性。解码后供 `Attributes(name)` 读取，空字节串与缺少后端不同。未知后端不参与选路，也不触发加载 |
| `storages` | 在目标段内按实例编号解析已有存储描述，保留条目的原始 `entryIndex`，不能按接收顺序重排 |

接收端先核对消息长度、编码、重复键、必填字段和格式，再验证实例身份、整数精度、区间溢出及重叠、区域覆盖、设备归属、权限与能力记录。64 位整数不得经浮点数转换。可跳过未知的可选字段。未知格式、无效权限或无法解释的必需语义使整份快照失效。全部通过才原子发布，迟到的旧编码不得替换新版本。

### 4.6 组件接口设计

以下是 `control_plane/` 内部的协作接口。控制模式、回调和本地导出入口由 TE 在组装实例时提供。宿主通过第 5 章的 TE 接口完成配置。

```cpp
/**
 * @brief Obtain peer snapshots through the configured P2P service or host callback.
 */
class ControlPlane {
public:
    /**
     * @brief Start the configured control channel.
     * @return K_OK if the selected control channel is ready, or the startup error.
     */
    Status Start();

    /**
     * @brief Fetch an authorized segment snapshot through the active control channel.
     * @param[in] peer Provider address or opaque authenticated host key.
     * @param[out] out Full encoded snapshot, valid only on success.
     * @return K_OK on delivery, the original exchange error, or a control timeout.
     */
    Status Fetch(const std::string &peer, std::string &out);

    /**
     * @brief Stop admission and detach pending calls from engine-owned state.
     */
    void Stop();
};
```

| 接口 | 前提与执行 | 失败后处理 |
| --- | --- | --- |
| `Start` | 每实例随初始化执行一次。检查模式匹配，在 P2P 下完成绑定，在嵌入模式持有回调副本 | 释放部分启动的入口，保留原错误。不得自动更换模式 |
| `Fetch` | 允许不同调用并发，调用外部代码时不持有段表锁或控制面全局锁。提供方通过 `SegmentManager::ExportSegmentDesc` 取得完整编码 | 调用方忽略失败输出。控制层不增加打开引用、不发布段记录、不自行切换后端 |
| `Stop` | 与在途查询互斥地停止接收，解除与 TE 状态的关联 | 已进入宿主的迟到调用只清理自身持有的引用 |

## 5. 对外接口

### 5.1 调用接口

| 调用方与时机 | 接口与输入 | 输出与并发约束 |
| --- | --- | --- |
| TE 初始化，每实例一次 | `Start()` 使用实例的运行模式与控制配置 | 返回 `Status`。控制入口准备失败须保留原因并回滚，不能发布可用状态 |
| SegmentManager 打开段或合并查新，每轮一次 | `Fetch(peer, out)` 输入对端控制地址或会话键 | 返回 `Status`。仅成功时交付完整编码。各轮独立持有结果，迟到回调不能覆盖新轮次 |
| TE 退出或启动回滚 | `Stop()` 停止接受新交换 | 返回 `void`。结束等待并隔离迟到输出，已开始的回调仍须持有有效上下文 |

应用直接使用 [TE 的 C++ 接口](详细设计.md#transferengine-公开声明)。公开的 `SegmentDescProvider` 来自 `datasystem::v2`，输入是未经改写的 `peer` 和剩余微秒数，最后一个参数接收完整编码。

```cpp
/**
 * @brief Configure the host callback and initialize an embedded engine.
 * @param[in,out] te Engine constructed in EMBEDDED mode, not yet initialized.
 * @param[in] provider Host callback safe for concurrent calls.
 * @return Initialization status of this engine.
 */
Status StartEmbedded(TransferEngine &te, const SegmentDescProvider &provider)
{
    te.SetSegmentDescProvider(provider);
    return te.Initialize();
}

/**
 * @brief Export the local segment for an authorized host session.
 * @param[in,out] te Initialized provider engine with published registrations.
 * @param[out] out Complete snapshot for delivery through the authenticated host session.
 * @return Original export status. Ignore the output on failure.
 */
Status ExportForSession(TransferEngine &te, std::string &out)
{
    return te.ExportSegmentDesc(out);
}
```

调用方在会话有效时才交付 `ExportForSession` 的成功输出。回调捕获的连接、会话或缓存必须由宿主保持有效至本次调用返回，不能只借用初始化栈上的变量。

**独立部署。** 提供方初始化成功后用 `GetLocalAddress()` 取得控制地址。访问方用这个地址打开段，调用成功后才使用返回的 `SegmentID`。应用另通过配置或控制消息取得本次传输的地址和长度。访问存储时，提供方保留原始 `Allocation`，向访问方交付 `Location` 和获准范围。`OpenSegment` 不枚举业务对象，也不建立数据连接。

<details>
<summary>读取应用已取得的发布地址 · C++</summary>

```cpp
/**
 * @brief Open the peer segment and synchronously read an authorized range.
 * @param[in,out] te Initialized engine.
 * @param[in] peer Provider control address from GetLocalAddress().
 * @param[in] address Published start address for this read.
 * @param[in] bytes Number of bytes authorized for the read.
 * @param[out] dst Writable local destination. Consume only after a successful read.
 * @param[out] segment Caller-owned handle if opening succeeds.
 * @param[out] result Empty on open failure, otherwise the transfer result.
 * @return Open status. The caller must check the transfer result separately.
 */
Status OpenAndRead(TransferEngine &te, const std::string &peer,
                   uint64_t address, size_t bytes, void *dst,
                   SegmentID &segment, std::optional<TransferResult> &result)
{
    result.reset();
    auto status = te.OpenSegment(peer, segment);
    if (!status.IsOk()) {
        return status;
    }
    Request req{Request::OpCode::READ, dst, segment, address, bytes};
    result = te.TransferSync({req});
    return status;
}
```

若打开失败则 `result` 为空，不能使用 `segment`。打开成功后，检查 `result` 中的传输状态。调用方可复用 `segment` 继续提交，结束访问时调用 `te.CloseSegment(segment)`。即使首次读取失败，也必须释放这次成功打开取得的引用。最后关闭遇到 `K_NOT_READY` 时保留句柄，排空后重试关闭。


</details>

**嵌入 DataSystem。** Worker 通过 `Create` 交付预留标识和本次获准的位置。文件与块设备的[位置消息](../allocator/StorageAllocator详细设计.md#locationid-编码与跨进程交付)用 32 字节承载定位字段、起点和长度。SDK 核验请求未越过业务范围，按成员内的绝对字节偏移构造请求。DataSystem 核对预留和对象版本，保留原分配并管理提交和重试。跨进程消息不传递分配器的归还权、段句柄或 C++ 对象内存。源位置变更时，DataSystem 先取得新位置和授权，再构造新请求。

### 5.2 部署与初始化参数

| 参数 | P2P | EMBEDDED |
| --- | --- | --- |
| `TransferEngine::Config::mode` | `P2P` | `EMBEDDED` |
| `ip` | 空值按[控制地址规则](详细设计.md#p2p-控制地址)选择本机地址，显式地址只绑定该地址。端口由系统分配 | TE 不为描述交换开启监听端口 |
| `SetSegmentDescProvider` | 设置后初始化报错 | 必须在初始化前设置，最后一次设置生效。JSON 只传递配置值 |
| `OpenSegment` 的 `peer` | 从提供方 `GetLocalAddress()` 取得的实际 `ip:port` | 在当前访问方实例内唯一定位提供方 TE 的宿主键 |

### 5.3 环境变量

本模块不另设环境变量。控制地址和模式使用 TE 配置。回调由宿主在进程内设置。

## 6. 约束与风险

### 6.1 约束

- **授权与定位分离。** 身份认证和整段授权通过后才交付编码。`peer`、版本号和地址均不能代替认证。段内登记仍受各自权限和范围限制。
- **分开计时。** 单次控制调用的预算只限定这一轮查询。授权有效期、快照缓存有效期各自约束可否继续使用，任一失效均须按段管理规则处理。数据请求继续遵守自身截止点。
- **待评审的接入边界。** P2P 两端采用何种凭据完成身份认证和整段授权，EMBEDDED 宿主如何将会话到期与主动撤销及时传递给已缓存的段，以及缓存的具体失效参数仍需联调前确定。无法核验时拒绝使用，不能将查新预算当作授权时长。

### 6.2 性能与资源上限

本模块位于**首次打开和失效后的等待路径**。若编码为 `D` 字节，单次成功获取需要交付 `D` 字节并解析一次。同段 `N` 个同时未命中的请求共享一轮查询和一份快照。若同时有 `M` 轮查询及尚未返回的逾期调用，每轮最大编码大小为 `Dmax`，仅这些调用的输出缓冲就可能占用约 `M × Dmax` 字节。稳定命中时，控制 RPC、回调、编码、解码次数均应为零。性能验证应区分冷启动、同版本重复打开、大块新增和同址重启。

| 影响因素 | 代价 | 控制方法 |
| --- | --- | --- |
| 每段的大块和后端数量 | 编码长度、首次解析耗时与缓存占用 | 提供方按版本缓存编码，池内的业务子分配不触发发布 |
| 同段并发未命中 | 大量相同请求及等待线程 | 段管理合并查询。控制面离锁执行，独立对端不共用一把长时间持有的锁 |
| 逾期回调 | 已返回的等待方不能释放仍在运行的回调和输出 | 记录未返回数量和最长滞留时间。宿主须遵守剩余预算，停止时不启动新调用 |
| 多实例 P2P | 每实例占用监听端口和连接资源 | 各实例独立绑定和释放。资源不足时报告原错误 |

### 6.3 风险与诊断

| 故障 | 处置原则 | 定位依据 |
| --- | --- | --- |
| 无法选址或绑定失败 | 初始化失败并回滚，禁止隐式切换到其他地址 | 实例、模式、选址或绑定阶段、原始错误 |
| P2P 旧连接断开 | 仅限只读描述查询在原预算内重试一次 | 对端标识摘要、控制连接状态、尝试次数与剩余时间 |
| 会话或授权无效 | 拒绝交付，停用受影响的旧授权，不允许换路径规避 | 实例、授权阶段与拒绝原因 |
| 回调失败、控制超时 | 失败忽略输出，逾期结果不再发布，其他请求独立推进 | 调用耗时、等待项数量、是否迟到 |
| 编码畸形或实例变化 | 畸形快照整份拒绝。同址新实例须重新核验，不沿用旧连接或旧导入 | 格式、实例标识、发布版本、查询轮次与失败阶段 |

沿用[追踪与日志](详细设计.md#追踪与日志)。日志不记录完整描述、原生访问凭据、回调输出或宿主会话密钥。控制查询合并时保留各原请求与同一查询轮次的关联。

## 7. 落地步骤

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | 双端 TE | 启停、模式校验、调用计时和迟到隔离 | 模拟回调和控制服务 | 所有等待态转换可验证 |
| P0 | P2P、SDK 与 Worker 适配 | 对接段导出与核验，完成两类通道 | 接入真实环境前确认第 6.1 节的授权与失效规则 | IT1、IT2，无独立控制端口且数据路径可用时能写回 |
| 联调 | 双端 TE 和宿主 | 合并查新、同址重启、退出清理 | 验证过的交换通道 | IT3、IT4，有效命中无控制调用 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `control_start_test.cpp` | 模式与启动 | P2P 配置回调、嵌入缺回调、重复设置回调、绑定失败 | 冲突时报错，合法设置取最后一次。失败无监听泄漏 | 两类模式的配置与回滚分支 |
| `control_fetch_test.cpp` | 查询预算 | 排队消耗全部预算、旧连接失效、明确拒绝、宿主返回错误并填写输出 | 余量不足不进入回调。失效连接最多重试一次，其他失败不重试或交付输出 | 初次请求、允许重试及禁止重试的路径 |
| `control_call_test.cpp` | 等待与退出 | 回调完成和超时、关闭同时发生 | 每轮只有一个终态。等待者退出后回调仍可安全返回，不修改旧调用方内存 | 等待态进入两种终态的所有路径 |
| `segment_codec_test.cpp` | 描述校验 | 重复键、未知格式、未知可选字段、整数精度丢失、越界、错误权限、空后端属性 | 必需语义无效时无部分发布。未知可选字段可跳过，空值与缺失分开 | 必需字段、可选字段与整数边界 |
| `control_fetch_test.cpp` | 分段收发与截断 | 长度前缀分段到达、连续报文、超限长度、正文截断及提前关闭 | 短读写不延长控制预算，截断不污染下一轮，校验失败不替换快照 | 前缀、正文、整帧及连接关闭分支 |
| `segment_codec_test.cpp` | 地址精度 | 编码并解码大于浮点精确范围的合法 64 位地址 | 往返地址逐位相同 | 高位地址和整数上界 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 1、5 | 同一 IP 上运行两个 P2P 实例，另测仅启用 SHM 的组合 | 并发启动后停止其中一个 | 监听端口不同，首次打开取得正确快照且不建数据连接，存活实例正常。仅 SHM 时不加载 libzmq |
| IT2 | UC2，目标 2 | 两个 SDK 使用相同 IP 和数值地址，Worker 按认证会话获取描述并写回 | 撤销其中一个会话 | 两者互不混用，旧授权失效，SDK 不监听控制端口 |
| IT3 | UC3，目标 1、5 | 同一段增加大块后并发查新 | 提供方同址重启，先拒绝新授权，再允许重新获取，最后交付旧响应 | 同轮一次控制调用，旧响应不能覆盖新实例 |
| IT4 | UC4，目标 1、2 | 阻塞宿主回调 | 触发超时和退出后再释放回调 | 无二次通知、越界写入、悬空引用或残留监听 |

### 8.3 性能与恢复验证

分别统计首次打开、有效缓存命中、查新和错误恢复的耗时及控制调用次数。按大块数和并发对端数递增，观察编码大小、常驻内存和逾期任务持有量。配合 [SegmentManager 的段访问与授权测试](SegmentManager详细设计.md#段访问与授权测试) 核对成功句柄数与引用计数。端到端时延沿用总篇的平均值、P99、P99.99 和 PMax 口径。
