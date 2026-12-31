# UB Transport 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，核对公开接口、协作流程与验收条件 |
| 阶段 | UB 插件开发与设备验证，DataSystem 现网路径在 P0～P2 保持不变 |
| 前置 | [TransferEngine 详细设计](详细设计.md) · [Transport 接口契约](Transport详细设计.md) · [UB 接入场景](概要设计.md#ub-接入示例) |

## 1. 需求背景与目标

Worker 批量写回 KV 时，多个对象可以共用发送通道，一条 URMA 工作请求（WR）也可能覆盖多个对象。若按对象独立建链和投递，现有合批收益会丢失。若按 WR 直接结算，应用又无法按原下标等待各项结果。`UBTransport` 在实例内复用登记和通道，将原生完成事件归并为逐项终态。

| 序号 | 目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 打开段无建链、无导入。首次选中 UB 才导入实际命中的块 | 设备联调 |
| 2 | 多个入口复用同一实现 | 单项写和 Worker 间批量写复用相同的投递、完成与故障处理 | DataSystem 接入 |
| 4 | 后端独立扩展 | TE 无需读取 Jetty 或 WR 状态即可处理成功、部分失败和迟到完成 | 插件开发 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 含义与作用域 | 有效期 |
| --- | --- | --- |
| 原生段 | 将本机已登记内存或远端授权块交给 URMA 后得到的访问资源 | 本地注册和远端导入分别持有，撤权并排空访问后解除 |
| Jetty 与发送通道租约 | Jetty 是设备投递资源，租约在一组兼容 WR 之间共享 | 后台取得，封口并满足归还或淘汰条件后结束 |
| JFC | 接收设备完成记录的队列 | 实例启动时准备，排空期间继续消费 |
| WR | 一次原生投递单位，可对应单项的一片或多个聚合成员 | 先建立关联，再投递。按原生编号归集事件 |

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
    class H,A,L,E,S,C,X,P,T,IX,IS,IT normal
    class IU focus
```

深色标出 **UB**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

`UBTransport` 是 [TransferExecutor](TransferExecutor详细设计.md) 可选的数据路径之一。发起端按原始请求访问已获准的两端范围，提供端负责本地注册、凭据交付和撤销。选路、业务发布、收发缓冲的分配和归还分别由上游负责。

### 2.3 协作方职责

| 方向 | 协作方 | 接口与责任 |
| --- | --- | --- |
| 上游 | TransferEngine | 经共用加载框架创建插件，启动、通知排空和等待后端退出 |
| 上游 | [SegmentManager](SegmentManager详细设计.md) | 以本地 `BufferDesc` 和 `Permission` 请求注册，取得可导出属性。解除登记前停止新引用 |
| 上游 | TransferExecutor | 传入 `BatchID` 及原始 `RequestID`，取得受理决定和稳定的 `Completion`，决定能否改选路径 |
| 下游 | URMA 设备和运行库 | 提供本地注册、远端导入、Jetty、WR 投递和 JFC 完成记录。原生句柄留在插件内 |

## 3. 典型使用场景（UseCase）

### 3.1 读取远端 DDR 与批量写回

```mermaid
flowchart LR
    E["TransferExecutor"] -->|"READ 一项或 WRITE 多项"| U["UBTransport"]
    U -->|"受理决定和逐项结果"| E
```

[概要设计中的 UB 接入示例](概要设计.md#ub-接入示例)对应单边读取。批量写回时，Worker 通过 TE 向 SDK 已登记的接收区提交多项 `WRITE`，对象版本、接收位置和业务发布由 DataSystem 管理。

| 操作 | 前提 | 成功结果 | 失败时调用方动作 |
| --- | --- | --- | --- |
| 单边读取 | 本地可写且已登记，目标块具有读权限 | 目标字节写入本地缓冲并可见 | 导入失败向上返回原错误，其他有效块可继续使用 |
| 批量写回 | 宿主已保留源对象和接收区，多个目标范围互不冲突 | 不同下标可乱序结束，结果按输入顺序交付 | 队列满直接报告，已投递且影响未知的写不得自动重放 |

### 3.2 两端启动、按块复用与退出

```mermaid
flowchart LR
    A["进程 A 的 TE"] -->|登记源块| U["A 侧 UBTransport"]
    B["进程 B 的 TE"] -->|登记接收区| V["B 侧 UBTransport"]
    V -->|单边读取| U
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 启用与登记 | 两端 TE 各自启用 UB 并登记 DDR，A 授予读权限 | B 打开 A 的段后具备授权描述，尚未创建数据连接或导入远端块 | 选中的插件启动失败时所属 TE 初始化失败，其他实例不受影响 |
| 重复读取 | B 先后读取 A 的同一登记块内两个不同对象 | 首次访问按需建链和导入，条件未变化时后一次读取复用原生记录 | 访问另一块需独立核验。原生登记失效后不得沿用旧句柄 |
| 部分投递后退出 | 应用停止提交，等待各受理项完成 | 已结束的项可独立交付，排空后释放本实例资源 | 投递状态不明时保持受影响的引用并报告故障，其他实例继续执行 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | 读取方 | 同一段内反复读取不同对象 | 1 | [按块导入](#远端内存段的按需导入) | IT1 |
| UC2 | Worker | Batch Get 聚合写回 | 2 | [批量投递](#批量写回与完成归并) | IT2 |
| UC3 | 执行器 | 部分投递、请求超时与停机 | 4 | [通道回收](#超时后的发送-jetty-复用) | IT3 |

## 4. 方案设计

### 4.1 类图

公开成员按 [`ub_transport.h`](../api/transfer_engine/transport/ub/ub_transport.h) 的声明顺序排列。图中 `+` 表示 `public`。`UBTransport` 为 `final` 类，构造函数为 `explicit`，析构函数及图中 11 个操作均覆盖 [`Transport`](Transport详细设计.md#41-类图) 的虚函数。`RegisterBuffer` 的 `attrs` 默认值为 `nullptr`。文件接口 `RegisterFile`、`UnregisterFile` 沿用基类默认实现，返回 `K_NOT_SUPPORTED`。

#### 后端公开接口

```mermaid
classDiagram
    direction TB
    class UBTransport {
        +UBTransport(const std::string &configJson)
        +~UBTransport()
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
    Transport <|-- UBTransport
```

#### 后端内部协作关系

```mermaid
classDiagram
    direction TB
    UBTransport *-- UrmaManager : 每实例一个
    UBTransport ..> UbBatch : 按批次槽访问
    UbBatch *-- UbTask : 按原下标保存
    UrmaManager --> UrmaSendLaneLease : 获取并结算
    UrmaManager --> UbWr : 关联原生事件
    UbWr --> UbTask : 记录成员覆盖范围
    UbWr --> UrmaSendLaneLease : 同组共用
    UrmaSendLaneLease ..> SettleAction : 返回处理动作
    UbTask ..> Completion : 发布快照
```

本篇定义 **7 个关键类型**，包括 3 个类、3 个内部记录和 1 个嵌套枚举。`Transport`、`BufferDesc`、`Completion` 以及 URMA 运行库类型沿用各自定义。字段、持有者与并发约束见 [4.5](#45-关键数据结构)。

### 4.2 开发视图

模块声明见 [`ub_transport.h`](../api/transfer_engine/transport/ub/ub_transport.h)。覆盖的接口遵循 [`transport.h`](../api/transfer_engine/transport/transport.h) 的入参、出参与完成约定。

```text
transfer_engine/transport/ub/
├── ub_transport.h      UBTransport 接口与私有 State 声明
└── ub_transport.cpp    插件导出、接管与 URMA 适配
```

每个启用 UB 的 TE 通过自己的 UB Transport 持有一个独立的 `UrmaManager`，按实例管理本地注册、远端导入、连接、完成队列（JFC）、后台线程和在途操作。UB 后端按 Transport 的生命周期改造 `UrmaManager`，从 `src/datasystem/common/rdma/urma_manager.{h,cpp}`、`urma_resource.{h,cpp}` 和 `urma_send_lane.h` 中复用原生注册、通道选择、投递和完成处理逻辑。对象元数据解析、大小协商、业务 RPC 和业务重试由 SDK 与 Worker 处理。

构建开关 `BUILD_UB` 生成 `te_plugins/libtransport_ub.so`。URMA 和配套用户态库由部署环境提供。实现文件通过[插件导出机制](../plugin/详细设计.md#开发者扩展接口)注册，无需业务手动装配。

```cpp
DS_EXPORT_PLUGIN(TransportFactory, "ub", UBTransport, AutoIfDevice("/dev/uburma/*"));
```

### 4.3 关键交互

#### 实例与资源归属

UB 插件协调进程级 URMA 库的初始化和反初始化。`Start` 为本实例准备设备和队列，每个 JFC 由单一进度机制消费。按[注销与停机契约](Transport详细设计.md#取消注销与停机)，`Drain()` 停止接收新工作，保留处理在途 WR 所需的 JFC 消费线程。TE 收齐终态并注销后，`Finalize()` 等待本实例的线程退出并释放设备资源。只有最后一个库使用者退出且相关访问已结束，才可反初始化 URMA 库。同进程其他 TE 的登记、连接和在途操作继续有效。

启动时设备、端口或队列准备失败，按相反顺序回收本次已就绪的资源并返回原始错误。登记阶段后端仅保留本地注册引用和可导出的访问属性。不能支持的组合返回 `K_NOT_SUPPORTED`，实际设备错误触发 TE 整批登记回滚。

```mermaid
sequenceDiagram
    participant T as TransferEngine
    participant S as SegmentManager
    participant U as UBTransport
    participant M as UrmaManager
    T->>U: Start()
    U->>M: 创建实例资源，启动 JFC 消费
    alt 资源准备失败
        M->>M: 停止已启动线程，逆序释放实例资源
        U-->>T: 返回启动错误
    else 就绪后宿主登记内存
        S->>U: RegisterBuffer(buffer, mode, attrs)
        U->>M: 复用有效句柄或 RegisterSegment
        alt 准备仍在进行
            U-->>S: K_NOT_READY，保留原描述重试
        else 本地注册成功
            U-->>S: K_OK，按导出要求返回属性
        else 原生登记出错
            U-->>S: 返回原始错误
            S->>U: UnregisterBuffer 撤销本批先前新增登记
        end
    end
```

#### 远端内存段的按需导入

```mermaid
sequenceDiagram
    participant E as TransferExecutor
    participant U as UBTransport
    participant B as UbBatch
    participant M as UrmaManager
    E->>U: Query(batchId, id)
    U->>U: GetRequest 校验两端 BufferDesc
    opt 本批首次使用 UB
        E->>U: AllocateBatch(batchId, requestCount)
        U->>B: 建立按原下标访问的槽
    end
    E->>U: Submit(batchId, ids, accepted)
    U->>B: 为受理项保存 UbTask 和截止点
    U-->>E: 逐项受理结果
    U->>M: 后台取得连接并匹配目标块
    alt 命中本设备有效导入
        M-->>U: 复用已持有的句柄
    else 首次访问该块
        M->>M: 合并并发导入，调用 urma_import_seg
        M-->>U: 返回句柄或原始错误
    end
    alt 准备成功且仍可投递
        U->>M: 校验访问范围，投递并跟踪 UbWr
    else 导入失败且未投递
        U->>B: 保存原始错误和 UNCHANGED
    end
```

**导入粒度是远端登记的内存块。** 一个 TE 段可以包含多块 DDR，每块由一份 `BufferDesc` 描述。导入是调用 `urma_import_seg` 将该块的原生描述转换为本机使用的访问句柄。数据在投递单边读写后才开始传输。同一块内的多个 KV 可以复用句柄，每次读写仍限于请求指定的区间。

1. **打开段。** TE 一次取得全部获准的内存描述并缓存在本地。此时 UB 不建链，也不导入原生段。
2. **定位目标。** TE 根据 `targetId` 和目标地址找到本次命中的远端 `BufferDesc`，通过 `GetRequest` 提供只读引用。`Query` 检查两端描述、权限和区间。选中 UB 后，TE 在本后端首次接收该批次时先调用 `AllocateBatch`，再调用 `Submit`。
3. **准备访问。** `Submit` 接管后快速返回。UB 工作线程选择本地和远端设备，建立或复用兼容连接，从目标块的 `BufferDesc::Attributes("ub")` 取出匹配远端设备的凭据。查到有效句柄就复用，仅在未命中时导入该块。投递前再核验登记、权限、范围和时限。
4. **失效与释放。** 对端重启、登记换代或授权失效时，停止使用受影响的旧记录，排空在途访问后解除导入。更新描述后，在下次实际访问对应块时准备新句柄。详见[段引用的关闭与刷新](SegmentManager详细设计.md#段引用的关闭与刷新)。

**连接与导入句柄分别复用。** 在同一 UB Transport 实例内，导入缓存按本地设备、远端段的发布实例、远端设备、登记基址和登记代次区分。对端身份和设备凭据来自目标块的只读属性。复用前还须核验授权范围、权限和有效期。同一设备路径上改变 KV 的偏移或长度仍可复用同一块的句柄。不同请求并发首次命中同一有效登记时共享一次导入，各自保留批次、原下标和时限。不同块可共用连接，各自按需导入。

例如，Worker 分别登记了 16 块 DDR，均已授权给 SDK。SDK 通过同一条 UB 路径依次读取第 3、3、7 块。假设首次调用前没有可复用的连接和句柄，期间设备、登记与授权保持有效。

| 操作 | 本地元数据记录数 | 新建 UB 连接数 | 本次新增原生导入数 | 累计持有的导入句柄 |
| --- | --- | --- | --- | --- |
| `OpenSegment` | 16 | 0 | 0 | 无 |
| 首次读取第 3 块，选中 UB | 16 | 1 | 1 | 第 3 块 |
| 再读第 3 块的另一个偏移 | 16 | 0 | 0 | 第 3 块 |
| 改读第 7 块 | 16 | 0 | 1 | 第 3、7 块 |

**导入失败。** 若第 7 块导入失败，错误只影响依赖该次导入的操作。未投递任何数据且已确认访问结束时，`GetTransferStatus` 为每个已接管的请求返回原始错误、`UNCHANGED` 和 0 字节。第 3 块仍可沿用有效的连接与句柄。若故障涉及共享连接或对端实例，按实际影响范围处理。不得把单块导入失败报告为 `K_CONNECT_FAILED` 触发自动回退。

#### 从操作区间生成 UB 读写请求

沿用[共用地址换算示例](Transport详细设计.md#ub-与-hixl-共用的地址换算)，B 的一次 `READ` 传输 64 KiB。UB 后端通过 `GetRequest` 取得请求与两端描述，使用 `MapPeerMemory` 核验访问范围。

| 位置 | 地址换算 | 原生投递所用资源 |
| --- | --- | --- |
| B 的本地内存 | `0x20000000 + 4 KiB = 0x20001000` | B 已持有的本地注册句柄 |
| A 的远端内存 | `0x10020000 + 32 KiB = 0x10028000` | A 授权的远端导入句柄。若原生接口使用段内偏移，则相对导入段基址 `0x10000000` 的偏移为 `0x28000` |

`READ` 从 A 读取到 B，`WRITE` 从 B 写入 A。切换方向要重新核验读写权限。每条 WR 在两端实际地址上各加一次分片起点相对操作起点的偏移。普通读写将两端句柄、地址、长度和方向交给 `PostJettyRw`，聚合写沿用 WR 链投递路径。分片范围始终受本次授权限制。

#### 批量写回与完成归并

**Worker 间 Batch Get。** 持有对象的 Worker 并行准备写回请求，通过一次 `TransferAsync` 提交。TE 将本批中同一对端、路径兼容且选中 UB 的操作交给一次 `Submit(batchId, ids, accepted)`。共享发送通道的范围限定在本次提交内。UB 仍逐项受理，按批次与原下标保留可查询的结果。

1. `Submit` 保存已接管操作并立即返回。UB 在后台为这组操作申请一次发送通道，占用一个对端在途名额。未接管的操作不参与投递。
2. 普通写可以并行投递多条 WR。满足聚合条件的小对象可分成多个 Gather Write 组。两条路径均复用本组的同一条通道。后端记录每项对应的 WR 和字节范围。部分投递失败时沿用 `ResolveSubmittedGatherWriteCount` 判断已投递范围。无法确定的 WR 视为可能已投递，禁止直接重放。
3. 所有投递线程都不再追加 WR 时，UB 调用一次 `Seal`。正常路径在已封口且在途 WR 数为零时归还通道。`Submit` 返回只表示受理判断完成。超时按[发送 Jetty 复用规则](#超时后的发送-jetty-复用)处理。

```mermaid
sequenceDiagram
    participant U as UBTransport
    participant M as UrmaManager
    participant L as UrmaSendLaneLease
    participant D as URMA
    participant B as UbBatch
    U->>M: 按本次 Submit 的兼容项取得通道
    M->>L: 创建一份租约
    loop 普通 WR 或聚合链中的每条 WR
        M->>M: 保存 UbWr 成员范围和通道代次
        M->>L: AddWr 在投递前记账
        M->>D: 提交 WR 或 WR 链
        opt 明确未投递的尾部
            M->>L: 对该部分逐条 CancelWr
        end
    end
    M->>L: 所有投递者结束后 Seal 一次
    D-->>M: JFC 可能乱序，亦可早于 Seal
    M->>L: 按原生编号逐条 CompleteWr
    L-->>M: SettleAction
    M->>B: 按 UbWr 归并到各 UbTask
    U->>B: 核对覆盖与可见性，保存逐项 Completion
```

投递前完成计数与事件关联，防止设备完成早于投递函数返回。最后一条完成和 `Seal` 均可触发结算，只有首次取得结算权的一方能归还或淘汰 Jetty。普通写与聚合写都按成员记录，不用组完成替代单项确认。后续追加的下标单独成组，不能追加到已封口的租约。

#### 单边读写的完成与可见性

UB 后端通过设备的原生完成记录和必要的设备同步确认访问结束与数据可见性。发起端通过 `GetTransferStatus` 收取结果，UB 数据通道无需对端软件逐笔应答。

| 操作 | 后端报告 `K_OK` 前必须确认的条件 |
| --- | --- |
| `READ` | 请求范围内的全部字节已写入发起端缓冲，约定的本地消费者可读取结果，设备已结束对两端的访问 |
| `WRITE` | 请求范围内的全部字节已写入对端缓冲，约定的远端消费者可读取结果，设备已结束对两端的访问 |

**选路。** UB 按设备、驱动、传输模式、内存类型及方向确定可用的完成保证。`Query` 只读检查本次操作是否满足条件。若无法通过原生机制确认目标可见性或访问结束，返回 `K_NOT_SUPPORTED`。同一路径的读写能力分别判定。实际投递只能使用满足上述条件的设备和通道。

**收取完成。** 后端复用 `CheckCompletionRecordStatus` 的事件解析逻辑，将 `URMA_CR_SUCCESS` 归入对应 WR。按子区间确认所有 WR 均成功且覆盖整个操作。若平台要求设备同步，后端异步完成同步并确认结果，`GetTransferStatus` 本身不阻塞。接管后若发生同步错误，按[完成契约](Transport详细设计.md#gettransferstatus-读取终态)处理，禁止把错误改报为选路阶段的 `K_NOT_SUPPORTED`。无法确认访问结束时保留在途引用。

**Set 示例。** 假设测试设备的最大写长度为 32 KiB，SDK 向 Worker 预留的 DDR 写入 64 KiB，分为两条 32 KiB WR。即使后半段先完成，UB 也要等前半段成功，并确认 Worker CPU 能读取完整范围、两端访问均已结束，才交付一次 `K_OK`。之后 SDK 按业务协议通知 Worker 发布对象。业务发布不参与 UB 的完成判定。

#### 部分投递与失败处理

UB 后端在投递前建立 `user_ctx → (批次内任务, 子区间, 通道代次)` 的对应关系，并逐条记录已交给设备的 WR。后续投递失败时，保留已投递部分的事件、内存登记、导入句柄及其与原任务和通道代次的关联，直至确认访问结束。清理事件容器不能作为访问结束的依据。

沿用最大写长度为 32 KiB 的测试条件，将 64 KiB 拆成两条 WR。第一条已提交，第二条被明确拒绝。此时 `accepted[0] = Status::OK()`，该项仍由 UB 负责，TE 不重投。若第一条随后成功且确认其余范围未改变，交付 `Completion{Status(K_URMA_ERROR, "Second WR rejected"), 32768, Completion::Effect::PREFIX}`。若无法判断写入范围，确认访问结束后报告 `UNKNOWN`。若仍可能有迟到访问，继续持有相关引用并跟踪原尝试。`URMA_CR_WR_FLUSH_ERR_DONE` 是 Jetty 生命周期事件，不能以其 `user_ctx` 完成某一条业务操作。

#### 超时后的发送 Jetty 复用

发送 Jetty 是 UB 用于投递 WR 的本地通信资源。`Wait` 等待到期且请求仍在途时只返回 `K_PENDING`。仅当请求的执行时限到期，UB 才停止为该请求追加投递，并检查本次占用的 Jetty 能否提前归还。

| 检查条件 | UB 的处理 |
| --- | --- |
| 无法按原生请求编号区分新旧投递、正在退出或已要求淘汰该 Jetty | 禁止提前归还。`BUILD_PIPLN_H2D` 构建会截短请求编号，整个构建禁用提前归还 |
| 投递线程尚未确认本次投递结束 | 等待投递线程封口（`Seal`）后重新检查。超时处理与正常完成并发时只归还一次 |
| 仍持有同一次通道租约，已封口且允许提前归还 | 在同一临界区内先把剩余 WR 计入该 Jetty 尚未完成的旧 WR 数，再移除活动租约。总数小于 32 时可归还健康的 Jetty，达到或超过 32 时将其移出复用池并执行排空和退出 |

例如，写入 A 超时时还有一条 WR 在途，健康的 Jetty 可交给使用另一段内存的写入 B。A 的迟到完成按原生请求编号识别，扣减旧 WR 计数，不能推进 B。若发生 Jetty 级故障，按实际影响范围处理所有相关尝试。

**归还 Jetty 不代表原请求已停止访问。** UB 仍须保留 A 的登记、导入句柄和事件关联。确认访问结束或已可靠隔离后，才能通过 `GetTransferStatus` 交付一次超时终态。若无法确认，隔离相关资源并上报。有限时限请求的[受理条件](Transport详细设计.md#submit-逐项接管)不变。

#### 退出与资源释放

```mermaid
sequenceDiagram
    participant T as TransferEngine
    participant U as UBTransport
    participant M as UrmaManager
    T->>U: Drain 拒绝新任务
    U->>M: 保持 JFC 消费并推进已受理项
    loop 已接管项尚未安全结束
        M-->>U: 归并迟到完成，保留在途引用
        T->>U: GetTransferStatus
    end
    T->>U: FreeBatch，撤权后 UnregisterBuffer
    T->>U: 后台 Finalize
    U->>M: 等待线程结束并释放实例资源
    U-->>T: 返回清理结果
```

若已接管的请求在排空期间仍需投递，后端须履行已受理操作的完成约定。未开始的操作可在确认不会访问后交付相应错误。无法确认停止时保留引用，TE 继续监测并上报。重复读取终态和销毁用户查询句柄均不改变后端的释放顺序。

### 4.4 模块依赖图

```mermaid
flowchart LR
    S["SegmentManager"] -->|RegisterBuffer| U["UBTransport"]
    E["TransferExecutor"] -->|Submit / GetTransferStatus| U
    U --> B["UbBatch"]
    U --> M["UrmaManager"]
    M --> L["UrmaSendLaneLease"]
    M --> R["URMA 运行库与设备"]
```

### 4.5 关键数据结构

下表给出插件内部的最小状态定义。`UbTask` 和 `UbWr` 可以内嵌在已有批次及原生事件存储中，无须为每个对象或分片独立分配。

| 类型 | 关键成员或取值 | 建立、持有与释放 |
| --- | --- | --- |
| `class UBTransport : public Transport` | 本实例的 `UrmaManager`、启动与排空状态、任务及结果容量 | TE 创建，成功退出后销毁。并发受理、查询和取消由后端同步 |
| `class UrmaManager` | 按设备的本地段、远端导入表、连接、发送通道、JFC 与原生事件索引 | 实例内独享。持有注册与连接至撤销并排空。禁止进程单例 |
| `class UrmaSendLaneLease` | Jetty、连接、原生编号下界、未完成 WR 数、封口和结算标记 | 一次兼容投递组共享。计数与封口竞争只产生一次结算 |
| `struct UbBatch` | 以 `RequestID` 为下标的任务槽和只读终态 | `AllocateBatch` 安装到当前实例的私有槽。`FreeBatch` 后释放，禁止反向强持有 `BatchID` |
| `struct UbTask` | 原下标、方向、两端范围及注册引用、单调截止点、已确认覆盖范围、`optional<Completion>` | 接管后保持到访问结束。首次结果交接可归还执行额度，轻量快照保留到批次释放 |
| `struct UbWr` | 原生编号、租约代次、对应 `UbTask` 与成员内偏移和长度列表 | 投递前建立。只对明确未提交部分撤记，迟到事件按原生编号归属 |
| `enum class UrmaSendLaneLease::SettleAction` | `NONE` 继续持有，`RELEASE` 归还，`RETIRE` 淘汰 | 租约操作的返回值。超时提前归还还需通过旧 WR 计数检查 |

**字段与范围约束。** 下表给出记录的逻辑类型。批次内可预留连续存储，成员列表可按索引引用批内区间。每条 WR 的编号与 TE 请求下标分别管理。

| 记录 | 字段及类型 | 约束 |
| --- | --- | --- |
| `UbBatch` | `size_t requestCount`、`RequestID → UbTask` | 容量依据原批次大小。仅已接管的原下标产生任务和完成记录 |
| `UbTask` | `RequestID id`、`Request::OpCode opcode`、`uintptr_t local`、`uint64_t remote`、`size_t length`、`std::chrono::steady_clock::time_point deadline` | 按字节核验完整范围。登记和导入引用保留至访问结束，截止点取自 `GetDeadline` |
| `UbTask` | 已确认的字节区间集合、`std::optional<Completion> result` | 从空集合开始，按 WR 成员范围去重归并。成功时全覆盖，只有访问安全后才发布只读结果 |
| `UbWr` | `uint64_t userCtx`、`UrmaSendLaneLease` 引用、成员列表 `(RequestID, size_t offset, size_t length)` | 偏移相对成员请求起点，以字节计。每个成员必须落在对应任务长度内，编号与租约代次共同识别旧投递 |
| `UrmaSendLaneLease` | `uint64_t requestIdFloor_`、原子计数 `pendingWrs_`、封口和结算标记 | 首次投递前计数为 0。`SettleAction : uint8_t` 的 `NONE`、`RELEASE`、`RETIRE` 值依次为 0、1、2 |

**并发与回收。** 发送线程先登记 WR 再投递，完成线程只对首次命中的有效事件结算。封口与完成中的最后一个条件满足时竞争唯一结算权。结果写入先于终态发布，并发读取不得看到部分写入。每次调用结束前释放批次访问锁，禁止持锁等待设备。

保存原生事件时引用稳定的内部任务槽，禁止持有 TE 传入的临时容器或借用的 `Request`。原生句柄、通道编号和这些记录都只在本进程有效。进程重启后重新登记和建链。

### 4.6 组件接口设计

以下为 `UrmaManager` 内部复用的签名。`AcquireSendLaneFromConnection` 在工作线程调用。原生目标指针借用连接持有的设备对象，访问结束前须保活连接。`CheckCompletionRecordStatus` 的数组来自一次设备批量收割。

```cpp
/**
 * @brief Acquire the local and remote Jetty handles for one live connection.
 * @param[in] connection Ready connection retained for the entire operation.
 * @param[out] jetty Acquired local send Jetty on success.
 * @param[out] targetJetty Borrowed remote target owned by the connection.
 * @return OK if both ends are usable, otherwise the provider error.
 */
Status AcquireSendLaneFromConnection(const std::shared_ptr<UrmaConnection> &connection,
                                    std::shared_ptr<UrmaJetty> &jetty,
                                    urma_target_jetty_t *&targetJetty);

/**
 * @brief Classify native completions by work request and retain individual errors.
 * @param[in] completeRecords Native completion records valid for this call.
 * @param[in] count Number of records in the array.
 * @param[out] successCompletedReqs Native IDs with successful completions.
 * @param[out] failedCompletedReqs Mapping of failed native IDs to provider errors.
 * @return Status of record processing, independent of each WR result.
 */
Status CheckCompletionRecordStatus(urma_cr_t completeRecords[], int count,
                                  std::unordered_set<uint64_t> &successCompletedReqs,
                                  std::unordered_map<uint64_t, int> &failedCompletedReqs);
```

| 接口 | 线程与输入 | 交接条件 |
| --- | --- | --- |
| `void AddWr()` | 投递线程，已登记原生事件 | 每条 WR 提交前占用一次计数 |
| `SettleAction CancelWr()` | 投递线程，设备已明确未接管 | 仅扣回未投递的 WR，禁止用于状态未知项 |
| `SettleAction CompleteWr(bool success = true)` | JFC 消费者，已识别当前原生编号 | 按完成结果扣减一次，不触碰新租约 |
| `SettleAction Seal()` | 当前组最后一个投递者 | 禁止追加，按待完成数判断能否结算 |
| `SettleAction ForceRelease()` | 超时处理方，已核对封口与代次 | 由资源管理方在同一临界区完成旧 WR 记账与 Jetty 归还 |

## 5. 对外接口

### 5.1 调用接口

对 TE 实现 [Transport](Transport详细设计.md) 的内存接口，文件接口沿用默认不支持。`AllocateBatch` 建立 `UbBatch`，`GetBatchData<UbBatch>` 仅在该槽有效期间使用。`Query` 不依赖私有批次，`GetTransferStatus` 成功且输出为空表示尚未完成。

#### 接口映射

| 调用方与时机 | 接口与参数 | 本后端的处理 |
| --- | --- | --- |
| TE 每实例启动一次 | `Start()` | 为本实例的 `UrmaManager` 准备原生资源、队列和进度线程 |
| 段管理按本地登记范围调用 | `RegisterBuffer(buffer, mode, attrs)` | 在 TE 登记内存时核验范围、设备上下文和 `mode`，复用 `RegisterSegment` 的原生注册逻辑。将句柄、实际注册范围和登记代次关联到稳定的 `BufferDesc`。重复登记或导出同一有效记录时复用注册，按授权范围提供访问凭据 |
| 执行器按候选、按项查询 | `Query(batchId, id) const` | 只读核验登记、授权和范围。按设备上限检查分片能否覆盖整项操作，并按方向核验[原生完成保证](#单边读写的完成与可见性)。无需已有连接或已导入的远端句柄 |
| 执行器每批首次选中本实例时一次 | `AllocateBatch(batchId, requestCount)` | 按原批大小建立 `UbBatch`，通过 `SetBatchData` 安装私有记录。建批不预留所有项的投递额度 |
| 执行器按组选定原下标，可追加 | `Submit(batchId, ids, accepted)` | 接管前复核本地登记并取得引用，保证注销不能在核验和取引用之间释放句柄。接管后由后端根据实际地址的 NUMA 位置选择芯片，异步建立或复用连接，按命中的 `BufferDesc` 查找或导入远端句柄，复用 `AcquireSendLaneFromConnection` 的通道选择逻辑。原生投递前再次核验权限、登记和剩余时限 |
| 执行器按已受理项并发查询 | `GetTransferStatus(batchId, id, out)` | 插件在内部批量收割 JFC，按原下标归并工作请求（WR）。接口读取已保存的单项结果。只有全部字节可见且访问结束才能报告成功 |
| 执行器请求取消单项 | `Cancel(batchId, id)` | 未投递项可以取消。已投递且无法单独停止时返回 `K_NOT_SUPPORTED`，继续跟踪原尝试 |
| TE 退出，停止派发后 | `Drain()` | 停收后继续推进已接管项，保留 JFC 及工作请求关联 |
| 执行器在该批最后一次后端调用退出后 | `FreeBatch(batchId) noexcept` | 全部结果交接后释放 `UbBatch`。WR 和发送通道按各自的完成条件归还 |
| 段管理撤销原登记时 | `UnregisterBuffer(buffer)` | 停止该描述的新访问，排空已接管的操作，解除描述与句柄的关联。最后一份引用释放时解除本地原生注册。业务内存由宿主回收 |
| TE 后台线程完成批次和登记清理后一次 | `Finalize()` | 阻塞等待本实例的线程与回调退出，释放本实例的原生资源，不影响其他 TE |

除 `FreeBatch` 返回 `void` 外，各接口均返回 `Status`。`attrs` 为可选输出，`mode` 为提供方授予对端的访问上限。`requestCount` 是原批大小，`accepted[j]` 对应 `ids[j]`。`Submit` 调用失败时本次未接管任何项且输出为空。调用成功时逐项检查 `accepted`。队列满的项返回 `K_TRY_AGAIN`，不重提、不换路。

每次成功的 `AllocateBatch` 对应一次非阻塞的 `FreeBatch`，即使后续所有项均被拒绝也须配对。建批失败由插件回滚，本次不调用 `Submit` 和 `FreeBatch`。

`GetTransferStatus` 成功且 `out` 为空表示仍在途。查询失败不能据此释放引用。`Drain` 非阻塞地启动排空。正常运行时可独立回收批次或注销登记，无需先退出实例。注销尚未完成时返回 `K_NOT_READY` 并保留登记。并发调用、超时和回收规则见 [Transport 接口契约](Transport详细设计.md#54-transport-接口契约)。

**登记与注销。** 耗时的原生登记在后台推进，未就绪时返回 `K_NOT_READY`，由 TE 按原参数复查。注销仍有访问或结果尚未交接时同样返回 `K_NOT_READY`。两种情况下均不得阻塞公共调用线程等待完成。

**本地登记失效。** UB 只在本地 `RegisterBuffer` 中建立原生注册。对已就绪的记录，若 `Query` 发现登记丢失或代次失效，返回 `K_NOT_FOUND`。若在 `Submit` 接管前发现，填写 `accepted[i] = K_NOT_FOUND`，该项无投递、无完成事件。TE 终止该项，恢复访问须重新经过登记流程。接管后发现失效则停止新投递，保留在途引用，确认访问结束后通过 `GetTransferStatus` 交付结果。查询、读写和故障处理均不得补做本地注册。

**调用示例。** 提供方已登记并授权写入 64 KiB，发起方发送区已登记，`peer` 是发起方打开段取得的句柄。请求字段中不指定协议。

```cpp
/**
 * @brief Submit a 64 KiB write and wait for the terminal result.
 * @param[in] te Initialized engine with an open peer segment.
 * @param[in] peer Segment holding the writable destination.
 * @param[in] source Registered local buffer covering 64 KiB.
 * @param[in] address Published start of the writable target.
 * @return The submission error or the final status of the single write.
 */
Status WriteBlock(TransferEngine &te, SegmentID peer, void *source, uint64_t address)
{
    Request req{Request::OpCode::WRITE, source, peer, address, 64 * 1024};
    auto result = te.TransferSync({req});
    return result.callStatus.IsOk() ? result.tasks[0].error : result.callStatus;
}
```

### 5.2 部署与初始化参数

#### UB 性能路径与适配边界

SDK 和 Worker 适配层传递现有 UB 配置的有效值。UB Transport 保留原生资源管理和数据投递逻辑。以下默认值针对 DataSystem 的 UB 路径，均由后端配置承接。

| 路径 | 适配要求 |
| --- | --- |
| 内存登记 | `urma_register_whole_arena` 默认 `true`，在池初始化时登记整块内存，复用登记和 NUMA 区间信息。SDK 的[四分区通信池](../allocator/BufferAllocator详细设计.md#主机内存布局)交付一条连续范围描述。显式按对象登记时由宿主在提交前按原区间登记，禁止与同一范围的整块登记叠加。两种方式都复用有效句柄 |
| 设备与 NUMA 亲和性 | 保留设备筛选、端口健康状态及 `ResolveNumaPostConfig`。启用亲和性时，`ub_numa_rr_type` 默认 1，按逻辑写选择源芯片。`ub_numa_src_chip_policy` 默认 1，在轮转基础上利用内存亲和性。保留按投递选择、在途 WR 计数和聚合写按源数据字节数选择主芯片的逻辑 |
| 连接与发送通道 | 保留连接复用、按对端限制在途数量、发送 Jetty 池预创建和补充、故障隔离与恢复探测。`urma_send_jetty_lane_pool_size` 默认 200，`urma_send_lane_count_per_peer` 默认 8，有效上限取二者较小值。DataSystem 进程的池预算不能按客户端、对象或请求重复分配 |
| 普通读写 | 普通读按设备最大读长度分片。`UrmaWriteImpl` 对超过 4 MiB 的写至少规划两片，同时遵守设备最大写长度，按实际片数均衡切分。一次逻辑写的多条 WR 复用发送通道 |
| Worker 间批量取数 | 保留整批共用一次发送通道租约、分散内存聚合写入（Gather Write）、WR 链投递和部分投递处理。保留现有连续写和聚合写共用租约的能力 |
| 完成处理 | 保留轮询和事件两种模式、每次最多收取 16 条原生完成记录、事件排空与重新使能、迟到完成识别和[超时通道复用](#超时后的发送-jetty-复用)。`GetTransferStatus` 并发读取已归并的请求状态，无需为每项请求单独轮询设备 |

### 5.3 环境变量

本插件不额外定义 TE 环境变量。显式名单使用 `"ub"`，自动发现检查 `/dev/uburma/*`。启动时核验运行库、设备、端口和 EID。选定后无法启动时由 `Initialize` 返回具体错误。

## 6. 约束与风险

### 6.1 约束

配置开关只决定是否交付插件。实际受理还要求两端登记、授权、整段可达及指定方向的可见性保证。有限时限请求须能在到期时停止新增投递并在有限时间内确认访问结束或可靠隔离，否则接管前返回 `K_NOT_SUPPORTED`。队列满在接管前按项返回 `K_TRY_AGAIN`，TE 不换路或后台补发。工作线程在接管后遇到通道紧张时按原截止点处理，不能把已接管项改报为提交拒绝。

### 6.2 性能与资源上限

**UB 位于每次读写的性能关键路径。** 批内兼容的 `N` 项写回共用一次租约。若实际投递 `W` 条 WR，设备产生对应的有效完成记录，则按每轮最多 16 条计算，最少需 `ceil(W / 16)` 次非空收割。聚合可降低投递数，成员范围仍须逐一校验。普通写仍满足设备分片上限与 4 MiB 分界。回收与完成路径禁止按成员各自轮询 JFC。

**接入时须对照的差异。** 现有实现可在读写时补注册，普通握手也会遍历并导入随握手携带的段。TE 将本地注册放在 `RegisterBuffer`，远端导入按首次实际访问的块触发。验证时分别记录本地注册成本、首块及后续不同块的首次访问时延和重复命中成本。原实现的对端名额等待不得阻塞 TE 的 `Submit`。后端接管后仍受原并发额度和请求剩余时限约束。接管前的提交队列满按 TE 契约返回 `K_TRY_AGAIN`。现有 Worker 在准备子请求前取得发送通道，开启回退且获取失败时整批走 TCP。接入后须对照首条 WR 投递时延和吞吐，核实宿主如何处理整批未投递的失败。部分投递或影响未知时，禁止重放整批。

### 6.3 风险与诊断

| 故障 | 观察依据 | 隔离与恢复原则 |
| --- | --- | --- |
| 通道池耗尽或设备不健康 | `urma_inflight_wr_count`、对端额度、Jetty 占用与淘汰数 | 区分受理前拒绝和已接管等待。故障通道退出，恢复探测成功后才可复用 |
| 建链或授权异常 | `urma_connection_setup_latency`、登记代次、设备及错误阶段 | 仅首笔数据投递前确认无副作用的建链失败可交付 `K_CONNECT_FAILED`，由 TE 判断是否换路 |
| 部分投递、错序或迟到完成 | 原下标、通道代次、WR 覆盖、原生错误和剩余计数 | 保留已投递与未确定部分，按原编号收尾。影响未知时禁止重放 |
| 注销或停机未排空 | 记录阶段、引用、待收割事件和隔离范围 | 注销忙返回 `K_NOT_READY`。保留实例和未解除资源，继续推进，禁止仅因超时释放 |

## 7. 落地步骤

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| 插件接入 | UBTransport | 每个 TE 配置独立的 UrmaManager 并完成本地注册 | 共用加载器、Transport 基类与 URMA 环境 | 两个 TE 互不影响，停机无重复反初始化 |
| 设备联调 | UrmaManager | 按块导入、共用租约、完成事件和迟到处理 | 独立管理实例、设备及完成通道 | IT1～IT3 通过，重复访问不增加原生导入 |
| 业务接入 | SDK 与 Worker | 对照原实现的 Batch Get，现网切换另行安排，按可互访范围整体升级 | 已通过设备联调的双端插件 | 正确性与 `kvtest` 分别验收，回退前排空新链路 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `ub_transport_test.cpp` | 批次受理 | 稀疏下标和多次追加，重复读取终态 | 每个受理下标一个终态，拒绝项无设备访问 | 首次、追加、拒绝和稳定终态 |
| `urma_send_lane_test.cpp` | 通道租约 | 交错 `Seal`、`CompleteWr` 和超时归还 | 覆盖 `NONE`、`RELEASE`、`RETIRE`，同一租约只结算一次 | 三个归还结果及完成次序 |
| `urma_completion_test.cpp` | 部分投递 | 聚合链部分成功、错误尾部和生命周期事件 | 只撤销确定未投递部分，原生状态无法确认时引用仍有效 | 未投递、已投递与状态不明 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 1 | 双端登记并反复访问同一块内的不同对象 | 切换块及登记代次，注入越界请求 | 首次按块导入，命中不重复导入，非法访问无原生投递 |
| IT2 | UC2，目标 2 | Worker 对 SDK 批量写回 | 混合稀疏下标与不同分片，打乱完成顺序 | 保留共享投递优化，逐项核对原下标、字节覆盖及可见性 |
| IT3 | UC3，目标 4 | 双端设备队列与并发 TE | 注入部分投递、超时、迟到事件和退出竞争 | 租约不重复结算，未确认的访问不释放，其他 TE 独立推进 |

#### IT1　UC1 登记、访问和导入

| 用例 | 必须观察到的结果 |
| --- | --- |
| 非零授权起点、两端偏移不同，读写各一次 | UB 与 HIXL 得到相同的本地和远端地址，只有方向变化。越界、整数溢出和权限错误均不触发原生提交 |
| UB 登记 1 GiB DDR 后重复导出，在偏移 2 MiB 和 8 MiB 处各传输 64 KiB | 只执行一次大块原生注册。两次操作复用句柄，各自按授权区间传输 |
| 记录两端 `RegisterBuffer` 与 `UnregisterBuffer` 的参数，执行一次跨机 `READ` 并关闭段 | 两端只登记和注销各自的本地内存，参数均满足 `local == true`。核对 `RegisterBuffer` 首次调用、异步推进和补取凭据时的 `mode` 均等于登记模式，且导出权限不超过该上限。选路和提交使用同一远端描述。关闭段不改变提供方的登记 |
| 授权 16 块分别登记的 DDR，重复打开后依次读取第 3、3、7 块 | 打开时只缓存描述。三次读取共建链一次，新增导入次数依次为 1、0、1。未访问的 14 块均无原生导入 |
| 第 3 块内多个 KV 并发首次读取，随后在同一授权范围执行写入 | 同一设备路径和登记代次只导入一次，读写逐项检查权限、偏移和长度。各项独立交付结果 |
| 并发首次读取同一条 UB 路径上的不同块 | 兼容操作共用一次建链，每个命中的块各导入一次。切换设备或同址换代后不能沿用旧句柄 |
| 某 UB 路径只能保证 `READ` 完成，无法保证 `WRITE` 对远端 CPU 可见 | 读取可参与选路，写入在 `Query` 返回 `K_NOT_SUPPORTED`。本次写入不通过 UB 建链、导入或投递 |
| SDK 提交一笔 64 KiB 写入，UB 拆成两条 WR 写入 Worker DDR，完成记录乱序，模拟必要的设备同步延迟 | 仅一条完成或同步仍在进行时不得报告成功。确认访问结束且目标可见后只交付一次成功。验证无逐笔软件应答，Worker 按业务发布顺序读到完整内容 |
| 第 3 块已导入，第 7 块首次导入失败，连接仍有效 | 仅依赖第 7 块此次导入的操作失败，不重放、不换路。再次读取第 3 块无需重新建链或导入 |
| 分别注入控制通道故障、授权拒绝和 UB 原生导入错误 | 前两种情况下 `OpenSegment` 失败且无新增引用。第三种情况下打开成功，传输阶段才触发原生错误，已受理的尝试按完成契约报告结果 |

#### IT2　UC2 分片与批量写回

| 用例 | 必须观察到的结果 |
| --- | --- |
| Worker 间 Batch Get，分别测试多个并行普通写和多个并行 Gather Write 组 | 同一批只取得一次发送通道。首条 WR 在途时允许其他投递线程复用同一通道。所有线程结束投递后封口一次，正常排空后只归还一次。对比两版的申请次数、投递次数、WR 与 SGE 数量及逐项结果。注入部分投递和无效 `bad_wr`，禁止漏记、误报或重放 |
| UB 普通写长度分别为 4 MiB、4 MiB 加 1 字节，设备最大写长度为 8 MiB | 分别投递 1 条和 2 条 WR。再压低设备上限，逐条比较两版的分片长度和所用芯片，另按最大读长度验证读取 |
| 相同的单对端与多对端并发负载，分别开启轮询和事件模式 | 按[性能验收口径](#83-性能与恢复验证)比较两版端到端时延，并记录发送池规模、对端额度、实际通道占用、每批完成数、吞吐和 CPU。验证池耗尽、端口故障、恢复和迟到完成 |

#### IT3　UC3 故障与并发

| 用例 | 必须观察到的结果 |
| --- | --- |
| UB 请求仍在途，单次 `Wait` 先到期，执行时限随后在投递期间到期 | 前者只返回 `K_PENDING`。后者停止追加投递，封口后重新检查，与正常完成并发时至多归还一次 |
| 禁用原生请求代次检查、启用 `BUILD_PIPLN_H2D` 或已请求淘汰 | 各场景均不提前归还 Jetty |
| 同一 Jetty 计入本次未完成的 WR 后，旧 WR 总数分别为 31 和 32 | 31 时健康通道可复用，32 时淘汰。计数包含此前未完成的旧 WR，迟到完成不漏计、不重复扣减 |
| B 复用 A 的 Jetty 后收到 A 的迟到完成 | B 的完成进度不变。A 的资源引用保留至访问结束或可靠隔离，超时终态只交付一次。无法确认时继续隔离并上报 |
| UB 查询成功后登记失效，随后同址重新登记 | 旧操作在接管前返回 `K_NOT_FOUND`，无投递、补注册或完成事件。新登记使用新代次 |
| UB 接管后并发注销，另一个 TE 在同设备继续传输 | 注销阻止新引用，旧操作排空并交付一次终态后方可解除相应登记。第一个 TE 停机不影响另一个 TE |
| 一个后端仍在注册，另一个已受理操作完成 | 能持续收取已有结果，撤销准备不会遗留登记或凭据 |
| 同一实例并发执行 `Query`、`Submit`、`GetTransferStatus` 及 `Cancel` | 选路无副作用。不同线程重复读取相同终态，单项结果与执行额度只结算一次 |
| 后端合批改变内部顺序，已受理项早于 `Submit` 返回完成，另有一项拒绝 | 插件先保存结果，TE 在决定明确后只查询已受理下标，拒绝项无访问、无终态记录 |
| UB 先完成 0、4，随后追加 5，注入 RDMA 上迟到的 5 和重复的 4 | 对照[混合批次示例](TransferExecutor详细设计.md#批内关联与乱序完成)，旧实例结果不能替代当前归属，单项结果不会被重复计数 |
| 首次并发提交两个可共用连接的操作，额度充足，剩余时限分别为 2,000 和 20,000 微秒，握手耗时 5,000 微秒 | 两项均在握手完成前受理，只触发一次建链。首项超时、未下发且目标未改变，第二项正常投递。每项各交付一次终态 |
| RDMA 受理写入后握手失败，UB 可用 | RDMA 报告该项未投递且已停止访问后才查询 UB。UB 沿用批次、原下标、地址和截止点成功写入。只交付一次成功，并能查到 RDMA 错误及切换记录 |
| 共享一次失败握手的两项中，一项到期，另一项仍有效 | 到期项不提交，仍有效项可回退。取消、撤权、登记失效、已投递分片、写入影响未知均不得触发建链失败回退 |
| RDMA 队列满，UB 和 TCP 可用，所有写入均被 RDMA 拒绝 | `TransferAsync` 返回 `K_TRY_AGAIN` 且无有效句柄。UB 和 TCP 均无查询、建链或提交。释放队列空间后没有后台补发或完成记录 |
| RDMA 已受理，建链失败后改投 UB，UB 队列满 | 按原 `RequestID` 查询该项返回 `K_TRY_AGAIN`，保留两次尝试的原因，不再尝试 TCP |
| 两项仅一项受理，另一项因队列满被拒绝 | `BatchID` 和两项编号有效，无需等待已受理项完成就能读取被拒绝项的错误。只重交被拒绝项，两处目标各写一次 |
| 测试后端最多保留 1,024 项，900 项执行中，124 项已完成但未交付，其他资源充足 | 新提交返回 `K_TRY_AGAIN`。令 `GetTransferStatus` 失败一次，全部记录仍保留。首次交付 64 项后可再接管 64 项，重复读取不再增加额度，无需应用调用 `Wait` |
| 建链期间受理额度耗尽 | 未接管项返回 `K_TRY_AGAIN`，不产生完成记录。已受理项继续建链，TE 不重复提交 |
| UB 拆分后部分投递失败、乱序或迟到完成 | 每项只接管一次、交付一次，已提交部分不会被重放。旧事件不命中新通道，生命周期事件不计作数据完成 |

### 8.3 性能与恢复验证

在同一设备、拓扑、数据量、并发度及请求分布下对照现有 Worker，沿用 DataSystem `kvtest` 的采样与验收标准，分别记录冷启动和稳态的平均时延、P99、P99.99、PMax。对端额度、JFC 收割数、首条 WR 投递时延、吞吐及 CPU 用于解释变化。重启对端后复测读取，确认旧连接、旧授权和旧导入均不可复用。设备可见性、迟到完成和性能须在目标硬件验证。

UB 原生机制可查阅 [openEuler URMA API 指南](https://docs.openeuler.org/zh/docs/24.03_LTS_SP4/unifiedbus/unifiedbus/urma/URMA%20API%20Guide.ch.html)。在目标机上应另行验证方向能力、设备可见性、超时后的排空证据和性能。
