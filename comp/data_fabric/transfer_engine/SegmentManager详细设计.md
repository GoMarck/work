# SegmentManager 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，核对公开接口、协作流程与验收条件 |
| 阶段 | P0 主机内存与模拟存储，P1 设备内存，多设备与单边访问按后端验收 |
| 前置 | [TransferEngine 总体详细设计](详细设计.md) · [段与地址](概要设计.md#segment-与-segmentid) · [控制通道](ControlPlane详细设计.md) |

## 1. 需求背景与目标

Worker 可在一块 1 GiB 的已登记内存中连续分配 4 MiB 对象。若每次访问都重新探测内存或交换整段描述，固定开销将随请求数增长。若只缓存地址，新增大块和同址重启又会使旧记录失效。

`SegmentManager` 在每个 TE 实例中维护本地登记与已打开的对端段。它把请求解析为受保护的访问范围，供 [TransferExecutor](TransferExecutor详细设计.md) 选路。对象分配、版本和复用时机仍由宿主管理。

| 序号 | 目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 登记后得到可用能力，打开段不建链，重复命中不再次探测 | P0、P1 |
| 3 | 统一内存与存储访问 | 同一段可定位不同成员，越界和越权均在数据投递前拒绝 | P0 模拟，存储专项 |
| 5 | 独立接入与横向扩展 | 同址重启可刷新，过期响应无法恢复旧凭据，实例之间互不干扰 | P0 起 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 含义与作用域 | 持有与失效 |
| --- | --- | --- |
| 本地登记批次 | 一次 `RegisterMemory` 提交的一组大块。与每次传输产生的 `BatchID` 无关 | 本实例建立，按原批次注销。不能逐对象注销 |
| 段快照 | 某个提供方实例在同一版本下的可发布成员和访问条件 | 提供方发布，访问方核验并缓存，更新时按版本替换 |
| 打开引用 | 显式打开一个对端段的使用权 | 成功打开增加一次引用，成功关闭减少一次，最后关闭后本地 `SegmentID` 失效 |
| 访问引用 | 请求执行期间对特定代次及范围的使用 | 执行器持有至该项访问结束。只读描述仍存活不能证明授权仍有效 |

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
    class H,A,L,E,C,X,P,T,IX,IS,IT,IU normal
    class S focus
```

深色标出 **SegmentManager**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

| 角色 | 入口与输出 | 责任截止点 |
| --- | --- | --- |
| 资源提供方 | 将本地地址、设备与授权转成登记记录和可导出的段快照 | 新登记整批发布。撤销时先停止受理，保留原生资源直至能安全注销 |
| 访问发起方 | 用 `peer` 打开段，维护句柄、远端快照和刷新进度 | 关闭最后一个引用时确认访问已排空。刷新失败不回退到过期授权 |
| 本地传输 | `LOCAL_SEGMENT` 直接走本地目标索引 | 发起方缓冲与目标分别做权限及范围校验 |

### 2.3 协作方职责

| 方向 | 协作方 | 交接内容 |
| --- | --- | --- |
| 上游 | TransferEngine | 转交登记、导出、打开、关闭和注销，管理组件启动、退出及实例隔离 |
| 上游 | TransferExecutor | 传入原请求，取得两端已解析描述或查新指示，负责选择后端、推进、超时与结算 |
| 下游 | [Platform](Platform详细设计.md) | 仅补查缺失的内存属性，返回已核实的范围、介质、设备和 NUMA 提示 |
| 下游 | [Transport](Transport详细设计.md) | 本地注册、撤权、排空和注销。首次传输由选中的后端按需建链和导入远端资源 |
| 双向 | ControlPlane | 出站获取描述，入站按授权交付导出结果，控制面不保存第二份段表 |
| 资源所有者 | 宿主与 [Allocator](../allocator/概要设计.md) | 保持分配和映射有效。宿主管理对象预留、业务授权、版本和旧访问终止 |

## 3. 典型使用场景（UseCase）

### 3.1 SDK 访问 Worker 已登记的对象池

```mermaid
flowchart LR
    W["Worker 通过本端 TE"] -->|登记、发布和撤销| S["提供方 SegmentManager"]
    A["SDK 通过本端 TE"] -->|打开和关闭| B["访问方 SegmentManager"]
    B -.->|获取已授权的段描述| S
    X["TransferExecutor"] -->|解析请求范围| B
```

| 操作 | 前置条件 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| Worker 登记整个池 | 大块就绪，Worker 持有原描述 | 一个批次覆盖所有大块，重复对象申请沿用原登记 | 任一必需注册失败时不交付半批，保留原池直到安全清理 |
| SDK 打开并写入 | 持有业务预留，获得目标地址和长度 | SDK 取得本地句柄，提交 `WRITE`。TE 复用覆盖该对象的大块 | 明确越界或越权时拒绝该项。仅查新条件满足时异步获取快照 |
| Worker 注销池 | 先停止交付和重试 | 整批注销成功，原池可留给新实例 | 忙时保持整批停用，保留原实例与大块，稍后重试 |

### 3.2 外部内存登记、扩容与注销

```mermaid
flowchart LR
    A["推理进程"] -->|登记外部范围| S["本端 SegmentManager"]
    W["Worker"] -->|追加或注销大块| P["提供方 SegmentManager"]
    S -.->|按需获取描述| P
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 外部内存登记 | 调用方持有张量，向本端 TE 提交地址和长度列表 | 同一批全部核验成功后发布，未提供的必要属性在本地补查 | 一块失败则回滚本批新增登记，已生效批次保持可用 |
| 新增内存 | Worker 登记新大块并发布可访问地址，SDK 已持有段句柄 | 已授权范围继续命中。新地址完全未命中时按需刷新，同一段复用授权 | 部分越界或权限不足直接拒绝。实例变化后重新核验授权 |
| 关闭或注销 | 访问方关闭最后一个引用，或提供方按原批次注销 | 对应访问排空后释放段引用或原生登记 | 忙时返回 `K_NOT_READY`。关闭保留打开引用，注销保持停用，调用方继续保留原资源 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker、推理进程 | 受管大块与外部内存登记 | 1 | [整批登记与回滚](#登记和注销已有内存) | IT1 |
| UC2 | SDK | 打开段并反复访问 | 1、3 | [段发布](#发布与授权)、[范围查找](#属性核验与范围查找)、[存储成员](#段与文件成员) | IT2 |
| UC3 | SDK、Worker | 新增内存或同址重启 | 5 | [关闭与刷新](#段引用的关闭与刷新) | IT3 |
| UC4 | 资源所有者 | 访问与注销竞争 | 1、5 | [按批次注销](#按原批次注销与变更权限) | IT4 |

## 4. 方案设计

### 4.1 类图

本模块有 **1 个核心类、3 个内部结构体和 1 个状态枚举**。每个 `SegmentManager` 维护本地登记表和对端段表。`MemoryDesc`、`BufferDesc`、`Request` 和 `SegmentID` 沿用已有定义。下文的内部字段和方法描述实现分工，调用方只使用 TE 公开接口。

公开成员按 [`segment_manager.h`](../api/transfer_engine/core/segment_manager.h) 的声明顺序排列。图中 `+` 表示 `public`。内部两种 `RegisterMemory` 均要求传入 `mode`，缺省权限由 TE 入口填入。

```mermaid
classDiagram
    direction TB
    class SegmentManager {
        +RegisterMemory(const MemoryDesc &desc, Permission mode) Status
        +UnregisterMemory(const MemoryDesc &desc) Status
        +RegisterMemory(const std::vector~std::pair~void *#44; size_t~~ &ranges, Permission mode) Status
        +UnregisterMemory(const std::vector~std::pair~void *#44; size_t~~ &ranges) Status
        +RegisterStorage(const StorageDesc &desc, Permission mode) Status
        +UnregisterStorage(const StorageDesc &desc) Status
        +OpenSegment(const std::string &peer, SegmentID &out) Status
        +CloseSegment(SegmentID segment) Status
        +ExportSegmentDesc(std::string &out) Status const
        +ResolveMemory(const Request &request, std::shared_ptr~const BufferDesc~ &source, std::shared_ptr~const BufferDesc~ &target, bool &refresh) Status
    }
```

#### 登记与快照的引用关系

```mermaid
classDiagram
    direction TB
    class LocalRegistration {
        +RegistrationState state
        +Permission mode
        +std::vector~std::shared_ptr~const BufferDesc~~ blocks
    }
    class RegistrationState {
        <<enumeration>>
        PREPARING
        READY
        REVOKING
        ISOLATED
    }
    class PeerSegment {
        +SegmentID id
        +std::string peer
        +size_t opens
        +uint64_t queryEpoch
        +std::shared_ptr~const SegmentSnapshot~ current
    }
    class SegmentSnapshot {
        +std::string instanceId
        +uint64_t version
        +std::vector~std::shared_ptr~const BufferDesc~~ buffers
    }
    SegmentManager *-- LocalRegistration : 本地批次
    SegmentManager *-- PeerSegment : 远端句柄
    LocalRegistration --> RegistrationState
    PeerSegment --> SegmentSnapshot : 当前授权版本
    LocalRegistration --> BufferDesc : 本地块
    SegmentSnapshot --> BufferDesc : 只读范围
```

### 4.2 开发视图

模块声明见 [`segment_manager.h`](../api/transfer_engine/core/segment_manager.h)。

```text
transfer_engine/
├── core/
│   ├── segment_manager.h       本地登记、段句柄和访问解析的内部接口
│   └── segment_manager.cpp     批量校验、范围索引、快照发布、刷新与排空
├── control_plane/              交换完整描述
├── platform/                   补查缺失属性
└── transport/                  原生登记与撤权
```

本模块在 `transfer_engine/core/` 内实现并编入 `libtransfer_engine.so`。沿用现有登记表的范围核验能力，本地表和对端表各自维护生命周期。内部类型无需安装到用户头文件，也不独立生成动态库。

### 4.3 关键交互

#### 内存登记与段访问

**UC1　初始化与整批登记。** 初始化时创建本实例空段及两张空表。TE 及所选后端就绪后，宿主显式登记。以受管内存为例，外部地址列表在占位后补查必要属性，后续路径相同。

```mermaid
sequenceDiagram
    participant TE as TransferEngine
    participant S as SegmentManager
    participant L as LocalRegistration
    participant P as Platform
    participant T as Transport
    participant V as SegmentSnapshot
    TE->>S: RegisterMemory(desc, mode)
    S->>L: 检查冲突，整批占位 PREPARING
    loop 每个大块，已离开段表锁
        opt 必要属性缺失
            S->>P: Probe(input, out)
            P-->>S: 补充属性或返回错误
        end
        S->>T: RegisterBuffer(buffer, mode, attrs)
        T-->>S: 本块注册结果和可导出属性
    end
    alt 全部满足登记条件
        S->>V: 构建新版本
        S->>L: 原子切换到 READY 并发布
        S-->>TE: K_OK
    else 检查或注册失败
        S->>T: 逆序撤销本轮新增注册
        alt 已回滚
            S->>L: 撤销本批占位
            S-->>TE: 原始错误和受影响范围
        else 回滚未完成
            S->>L: ISOLATED 保留批次和清理进度
            S-->>TE: K_ROLLBACK_INCOMPLETE
            TE->>S: 宿主以完整原输入调用 UnregisterMemory
            S-->>TE: K_NOT_READY 或 K_OK
        end
    end
```

##### 登记和注销已有内存

使用 [BufferAllocator](../allocator/BufferAllocator详细设计.md) 时，宿主调用 `te.RegisterMemory(memory.Describe())`。[`MemoryDesc`](../allocator/BufferAllocator详细设计.md#memorydesc-与大块初始化) 按值返回，字段公开。宿主可读取字段并初始化对应内存，登记时原样传入描述。TE 直接复用 `desc.blocks` 中各块的地址、长度、类型及已知设备和映射属性，建立后端使用的 `BufferDesc`。登记完成后，TE 保留必要的元数据和注册引用，宿主可保存该快照用于注销。布局和分配属性不变时，也可再次调用 `Describe()` 取得等价描述。容量和 JSON 配置由分配器解释，TE 和 Transport 无需持有具体分配器或识别 arena。

框架使用 `std::vector<std::pair<void *, size_t>>` 将外部内存的首地址与字节数逐项配对。每次 `te.RegisterMemory(ranges)` 登记一批，单个范围也用列表，例如 `te.RegisterMemory({{dst, size}})`。Python 对应 `te.register_memory([(dst, size)])`。两种来源的内存都由原所有者持有。

**按批次限定对端访问方向。** 两个重载都接受可选的第二个参数 `mode`。同一次调用的所有范围使用相同模式。需要不同模式时分批登记。TE 将模式保存在登记记录中，整批登记成功后自动纳入本地段，应用无需另行发布内存。

| 登记示例 | 对端可向该范围发起的操作 | 典型用途 |
| --- | --- | --- |
| `te.RegisterMemory(memory.Describe())` | `READ` 和 `WRITE`，默认 `Permission::RDWR` | Worker 读写共用的缓存池 |
| `te.RegisterMemory(weights.Describe(), Permission::RDONLY)` | 仅 `READ` | 推理进程之间共享权重 |
| `te.RegisterMemory({{dst, size}}, Permission::WRONLY)` | 仅 `WRITE` | SDK 供 Worker 写回的接收区 |

`mode` 限定对端以该批内存为目标时允许的操作。TE 结合资源本身的限制确定可发布的读写权限，后端只能在该权限内执行。无法保证只写的路径不能把 `WRONLY` 放宽为 `RDWR`。提供方本地使用这块内存时按实际访问能力校验，例如 SDK 仍能在传输完成后读取接收区中的数据。

**登记期间只准备本地资源。** 两端分别登记自己的内存。TE 复用已知信息，按需取得缺失属性并汇总各后端的注册结果。登记不建立对端连接。

1. **校验并占位。** TE 将 `MemoryDesc.blocks` 或外部地址列表转为半开区间，保留原输入下标。访问模式无效、空批次、空地址、零长度或地址溢出时整批返回 `K_INVALID`。按基址排序并检查批内冲突。随后在同一临界区内核对本地段的已有登记及占位，通过后为整批范围占位。完全重复、包含、部分重叠均拒绝，相邻块可独立登记。不同段可使用相同数值地址。同一段内，即使设备不同，只要请求不能唯一定位也要拒绝。占位立即约束本地查找，尚不向对端发布。
2. **确定内存属性。** 对受管内存直接采用分配器记录的 `kind`、`deviceId` 和 `shm`。外部地址及缺少的必要属性由 `Platform` 按能力探测。主机内存的 NUMA 提示按需获取。宿主选择布局，分配器在建池时执行放置。一个登记大块可以覆盖多个 NUMA 区间，不能由 arena 数或配置推断实际分布。探测结果须覆盖整块，不能仅由首地址推断全段。TE 不反查分配器，不为复核同一事实再次探测或逐页扫描。各后端共享已有结果。探测和后端调用均在段表锁外执行。
3. **注册本地范围。** TE 为每块建立稳定的 `BufferDesc`，向适用的后端调用 `RegisterBuffer(buffer, mode, attrs)`。`mode` 沿用 `RegisterMemory` 指定的对端权限上限。各 Transport 在注册时确认自身所需的分配来源、设备上下文和原生访问条件，按需取得或复用句柄。后端私有信息由本实例保存。
4. **汇总结果。** TE 按块收集[注册状态](Transport详细设计.md#内存和文件注册)，仅将就绪的能力加入候选。`K_NOT_READY` 表示后端正在准备，`K_TRY_AGAIN` 表示尚未接管。TE 按注册契约继续推进。并发传输命中准备中的范围时[直接拒绝该项](#发起方缓冲的登记要求)。

**整批发布或回滚。** 每块至少要有一个本地后端就绪。没有可用后端且只有明确不支持的结果时，登记返回 `K_NOT_SUPPORTED`。可选后端明确返回 `K_NOT_SUPPORTED` 时只排除该路径。实际探测或注册出错时，即使其他后端已就绪，TE 仍停止发布，记录范围和失败后端或探测器。参数或授权错误不得通过换路绕过。`Config::transports` 决定启动名单，`Available()` 只表示实例可用。

整批成功后，TE 一次发布就绪快照。失败时停止新增工作，排空并撤销本批新增的登记和引用，保留其他批次。确认回滚完成后才撤销占位并返回原错误。

**回滚未完成。** 对 `MemoryDesc` 和外部范围列表采用相同规则。若本批仍有未排空的登记，`RegisterMemory` 返回 `K_ROLLBACK_INCOMPLETE`，消息含原始错误码、输入下标、后端及清理原因。`LocalRegistration` 保留完整输入身份、占位和各后端进度，不发布资源。宿主保留 TE、完整输入和底层内存，以原参数调用 `UnregisterMemory` 继续清理。`K_NOT_READY` 时只重试未完成的清理，`K_OK` 才解除本批保活。无法确认安全时继续隔离并报告。普通登记失败或重复登记不授权注销旧批次。

例如，普通 DDR 在 TCP 上就绪，RDMA 明确不支持该范围，仍可发布 TCP 能力。若 RDMA 原生注册发生设备错误，整批失败。对于 [`HccsFabricMem`](HIXL详细设计.md#hccsfabricmem-的分块与引擎绑定)，HIXL 按该模式完成所有规定的绑定。16 块中只要有一块缺失所需绑定，其他后端的成功也不能使 Worker 就绪。

**本地属性与导出属性分开。** 例如，`MemoryDesc::Block::shm` 中的借用 FD 和块起始偏移供本进程 SHM 后端核验。`SegmentManager` 把它们放在本地 `BufferDesc::Attributes("shm")` 中。`RegisterBuffer` 的输出 `attrs` 只能携带获准发布的后端信息，禁止直接序列化本地属性。选中 [SHM](SHM详细设计.md) 后才交付 FD。

**登记准备的待评审边界。** 后端用 [`K_NOT_READY` 和 `K_TRY_AGAIN`](Transport详细设计.md#内存和文件注册) 区分已接管与未接管。同步登记的准备预算和预算耗尽时对调用方返回的错误仍需确认。未接管时可在本轮预算内退避重试，不能另起一轮计时。此处不能借用数据请求的 `timeoutUs` 或控制查询时限，也不能把准备中判作成功。

登记属性的核验依据、范围索引和发布条件见[属性核验与范围查找](#属性核验与范围查找)及[登记结果的使用](#登记结果的使用)。

##### 发起方缓冲的登记要求

`Request.source` 表示发起方持有的连续缓冲。`WRITE` 要求这段内存可读，`READ` 要求它可写。TE 按 `source` 和 `length` 核对完整范围，使用同一套规则受理同步和异步请求。

| 本地范围 | 处理规则 |
| --- | --- |
| 由一笔就绪登记完整覆盖 | 复用已有 `BufferDesc`，核验权限并取得在途引用后提交 |
| 完整落在已占位、正在登记的范围内 | 该项立即返回 `K_NOT_READY`，不等待登记完成，也不按未登记缓冲选路 |
| 与登记和占位均无交集的普通 DDR | 仅可直接用于同机 SHM 或普通 TCP。该地址不导出给对端 |
| 部分相交、跨块或与正在注销、隔离的范围相交 | 拒绝该项，不得按未登记缓冲重新提交 |

地址查表未命中不能证明该地址有效。调用方须保证未登记的地址属于 CPU 可按请求方向访问的普通主机内存。HBM 等设备内存须先登记。TE 拒绝空指针、零长度、地址溢出和已识别的未登记设备内存。宿主须保持缓冲有效至同步返回或该项进入终态。`Wait` 超时返回 `K_PENDING` 时不能释放或复用。

**目标范围始终需要登记和授权。** 这包括 `LOCAL_SEGMENT` 下的目标。未登记的发起方缓冲不加入段，也不成为其他实例可以访问的目标。Worker 通过 `WRITE` 向 SDK 写回数据时，SDK 的接收区是该操作的目标，仍须提前登记。

**调用方准备实际收发区。** 若仅有 UB、RDMA 等要求登记的路径可用，直接提交未登记的普通 DDR 时，该项返回 `K_NOT_SUPPORTED`。调用方可以提前登记原缓冲。若原缓冲不适合登记，独立应用或集成 TE 的宿主可自行分配和登记可复用缓冲，按下表提交。TE 不自动登记原地址，也不分配中转区或代为拷入、拷回应用数据。

| 方向 | 调用方在提交前准备 | `Request.source` | 调用方在传输后处理 |
| --- | --- | --- | --- |
| `WRITE` | 将待发送数据拷入已登记的发送区 | 发送区实际地址 | 确认传输结束且无需重试后复用发送区 |
| `READ` | 预留已登记的接收区 | 接收区实际地址 | 成功后按需拷回应用内存，再复用接收区 |

TE 的完成结果只覆盖请求指定的范围。`READ` 的拷回由调用方完成。对于 Worker 发起的 `WRITE`，SDK 提供的是远端目标，地址填在 `targetOffset`，不属于上表的发起方缓冲。

##### Segment 的发布与访问

**一个 TE 实例对外提供一个 Segment。** `RegisterMemory` 和 `RegisterStorage` 成功后自动更新本地段及可导出的只读快照。内存按批次注销，存储按实例注销。调用方无需创建段。嵌入模式由宿主负责将导出结果交付给获准的对端。

**段句柄标识资源提供方。** 例如，SDK 用 Worker 的控制地址 `192.168.1.10:12345` 打开段，把返回的 `workerSeg` 填入 `Request::targetId`。访问 Worker 的 DDR、HBM、同机文件或远端 NVMe-oF 命名空间时都可以复用这个句柄。只有资源由 SDK 自己的 TE 登记时才使用 `LOCAL_SEGMENT`（保留值 0），无需打开和关闭本地段。

`peer` 定位资源提供方。`libtransfer_engine.so` 内的进程级原子计数器从 1 起分配非零的 `uint64_t` 段句柄，不回收、不回绕，耗尽时报错。每个 TE 独立维护句柄表。访问方重建 TE 后必须重新打开段，旧句柄不能跨实例或进程使用。数据通道的网卡、设备和服务地址由后端管理。

###### 发布与授权

1. **登记。** 提供方以 `Permission` 限制一批内存或一个存储实例的对端访问方向。后端生成与实例及设备上下文绑定的访问信息。发布失败时回滚新增引用，其他已发布资源保持有效。
2. **打开。** [控制通道](ControlPlane详细设计.md#控制通道与描述交换)认证双方身份并核验当前会话是否可取得整段。授权失败不交付描述。`OpenSegment(peer, out)` 校验完整快照，将各登记的有效权限关联到本地句柄。首次打开失败不留下映射，重复打开失败不增加引用。此阶段不建数据连接，也不导入原生资源。
3. **交付位置。** 提供方按业务请求交付内存地址和长度，或 `Location` 和获准的字节范围。新文件属于已开放的目录时可沿用原句柄。若只获得目录的读权限，即使本机可以直接打开文件，TE 也会在投递前拒绝写入。
4. **访问。** 提交时 TE 复核段身份、登记代次、权限、有效期和边界。执行方取得在途引用。首笔传输只为[选中的路径](TransferExecutor详细设计.md#选路与调度)按需建链，不为每个分片重新打开段。权限不足时不得通过切换后端或委托对端执行来绕过限制。

内存按发布地址定位。若提供方发布的起点为 `0x800000`，读取其中偏移 4096 字节的数据时，`targetOffset` 为 `0x801000`。若同一段中不同设备的地址范围重叠，导致同一请求无法唯一定位，TE 拒绝发布有歧义的范围。文件与命名空间的定位规则见[段与文件成员](#段与文件成员)。

**UC2、UC3　从打开段到命中或查新。** 首次显式打开由调用方等待结果。已打开段上的请求查新由控制任务推进，提交线程继续处理其他项目。

```mermaid
sequenceDiagram
    participant E as TransferEngine
    participant S as SegmentManager
    participant C as ControlPlane
    participant R as PeerSegment
    participant X as TransferExecutor
    E->>S: OpenSegment(peer, out)
    S->>C: Fetch(peer, out)
    C-->>S: 完整授权快照
    S->>R: 核验 SegmentSnapshot，建立打开引用
    S-->>E: SegmentID
    X->>S: ResolveMemory(request, source, target, refresh)
    alt 有效范围完整命中
        S-->>X: K_OK，返回访问引用
    else 远端完全未命中或描述失效
        S->>R: 复查版本，合并同段刷新
        S-->>X: K_NOT_READY，refresh 为真
        S->>C: 控制任务 Fetch
        C-->>S: 当前查询轮次的结果
        alt 授权仍有效且轮次匹配
            S->>R: 原子替换快照，保留句柄和打开计数
            X->>S: 按原截止点再次 ResolveMemory
            S-->>X: 引用或本次最终错误
        else 查询失败或失效
            S-->>X: 失败，禁用受影响的旧范围
        end
    else 越权或跨界
        S-->>X: 拒绝，不查新
    end
```

###### 段引用的关闭与刷新

| 事件 | TE 的处理 |
| --- | --- |
| 重复打开 | 相同授权条件下重复打开同一 `peer`，复用句柄和仍有效的描述。每次显式打开成功增加一次打开引用，每次关闭成功释放一次。内部刷新和在途访问不增加打开引用 |
| 最后一次关闭 | 在途访问或后端尚未排空时返回 `K_NOT_READY`，映射、引用数和可用状态不变，仍允许正常打开。最后一次成功关闭才移除映射，旧句柄永久失效，重开取得新 ID。`Finalize()` 发起剩余引用的清理 |
| 后端释放空闲文件句柄 | 保留段引用和存储登记。再次访问时核验目录映射、登记代次及权限，按需重新打开文件 |
| 成员注销或权限收窄 | 停止受影响范围的新访问，排空已受理操作，完成必要的硬件撤权。其他独立授权仍可使用。连接断开或授权过期不能证明旧访问已经结束 |
| 新增内存或原地址重新登记 | 整段授权覆盖后续发布的新内存，未命中时按需查新。原地址重新登记时核验新代次。未变且仍有效的登记、导入和连接可复用。刷新不得扩大既有授权，扩权须重新授权并打开段 |
| 提供方同址重启 | 发现 `instanceId` 变化时保留本地句柄和打开引用数，停用旧权限、凭据、导入记录与连接。重新核验新实例与整段授权，成功后按需准备新路径，即使版本和地址相同也不得沿用原生记录 |
| 刷新失败或授权被拒绝 | 向调用方报告错误，受影响的范围保持不可用。不得回退到旧凭据。保留映射供后续刷新或关闭 |
| 提供方更换 `peer` | 对新标识调用 `OpenSegment`，旧句柄不会自动跟随，旧引用按原流程关闭 |

**按需刷新。** 命中有效缓存时直接使用。远端内存完全未命中、描述到期、收到失效提示或后端明确报告远端描述过期时，复用打开段的描述获取流程。权限拒绝、明确越界、本地未命中、队列满和普通 `K_NOT_FOUND` 均不能据此推断对端换代。

1. **合并查询。** `SegmentManager` 先复查当前快照，仍需刷新时让同段的线程和批次共用一轮查询。等待网络响应时不持有段表锁。仍有效的成员可继续访问。每项最多等待一次在自己未命中后启动的查询。若加入时本轮已经启动，查询成功后仍未找到，可与其他项合并补查一次。控制失败、越界或权限拒绝不补查。
2. **独立计时。** `TransferAsync` 不在调用线程等待控制 RPC。就绪项照常提交，需查新的项由 TE 持有。取得新描述后，`TransferExecutor` 逐项复核范围、权限和剩余时间，再提交给后端，已取消项不再提交。各项沿用原请求截止时间，到期未投递的项停止投递，不缩短其他项预算。后加入者不能延长本轮时限。全部等待者退出后停止无用工作，丢弃迟到结果。`Wait` 超时只返回 `K_PENDING`，不取消请求。
3. **发布前复核。** 核对段记录仍存活、查询轮次仍有效、授权未撤销及快照未过期。拒绝迟到响应恢复旧权限、覆盖新描述或重建已关闭句柄。段版本、单块登记代次和 HIXL 的 `registrationEpoch` 各自独立。
4. **失效检测。** P2P 可用通知提前使缓存失效，EMBEDDED 通过原回调查新。漏通知时在缓存到期后的下次访问核验，已知失效和授权到期优先。无需逐次版本 RPC 或专用探活线程。缓存命中期间无法保证立即发现重启。后端必须阻止旧会话访问新资源，不能保证隔离时须在投递前重新核验，无法核验则拒绝。

已投递的操作仍按原实例和登记代次跟踪，直至确认访问结束。新描述仅供后续尝试使用。查新只恢复后续选路所需的信息。内存直传只有在尚未投递且符合[建链失败回退条件](TransferExecutor详细设计.md#建链失败后的自动回退)时才自动换路。已投递的项按[安全重试条件](TransferExecutor详细设计.md#重试与回收)由宿主另行决策。无法确认源版本稳定的在途读取、结果未知的写入都不能因刷新成功而重放。宿主核对数据版本、租约或预留，必要时重新取得业务位置并发起新请求。TE 不根据地址相同推断数据相同。

关闭段只释放 TE 的访问引用。MemoryEngine 独立核验直接访问权限并管理视图。宿主在复用空间前须封闭旧请求的提交和重试入口，确认传输、独立视图及其他业务引用均已结束。验收见[段访问与授权测试](#段访问与授权测试)。

##### 注销与关闭的区别

**UC4　先阻断新访问，再解除本地登记。** 关闭对端段释放的是访问方的打开引用。最后关闭遇忙仍保留有效映射。注销本地登记遇忙则必须维持停用，两种 `K_NOT_READY` 的后续动作不同。

```mermaid
sequenceDiagram
    participant E as TransferEngine
    participant S as SegmentManager
    participant L as LocalRegistration
    participant X as TransferExecutor
    participant T as Transport
    E->>S: UnregisterMemory(原批次)
    S->>L: READY 转 REVOKING，撤销发布并保留占位
    X->>S: ResolveMemory 命中停用范围
    S-->>X: 拒绝新访问
    opt 仍持有访问引用或撤权未完成
        S-->>E: K_NOT_READY
        opt 已接管的传输仍在执行
            X->>T: GetTransferStatus
            T-->>X: 确认终态
            X->>X: 释放本项访问引用
        end
        E->>S: 使用原输入重试注销
    end
    S->>T: 完成撤权及 UnregisterBuffer
    alt 确认安全
        S->>L: 移除批次及占位
        S-->>E: K_OK
    else 仍无法确认
        S->>L: 保持停用，必要时转 ISOLATED
        S-->>E: 返回清理状态并保留资源
    end
```

###### 按原批次注销与变更权限

注销无需传入 `mode`。宿主用同一 TE 和同一种入参调用 `UnregisterMemory(desc)` 或 `UnregisterMemory(ranges)`。TE 按地址域、原基址和长度匹配完整范围集合，受管内存还须匹配原分配属性。顺序不影响匹配。未知范围、子集、拼接多个批次或更改长度均返回 `K_INVALID`，不改变登记。需要独立注销的范围应分批登记。[宿主迁移适配器](详细设计.md#新旧版本共存)按旧接口的逻辑地址注销授权成员，适配器通过内部登记表处理，不对新版接口提交原批次的子集。

匹配成功后，TE 将整批从可访问范围和导出快照移除，内部保留冲突范围和各后端的清理进度。直至解除登记，禁止重叠登记或按未登记 DDR 访问。其他独立批次继续工作。

| 并发阶段 | 约束 |
| --- | --- |
| 查找与受理 | `SegmentManager` 在同一临界区内核验状态、代次和权限并取得访问引用。后端接管与停止受理互斥。只读描述或 `Query` 成功不能代替访问引用 |
| 排空 | 追踪已接管的准备任务、在途访问、待收取的完成、发布引用和后台注册。失去授权的尝试不能改走其他后端。逐批清理，无需为一批调用整个 Transport 的 `Drain()` |
| 重试注销 | 尚有未解除的访问或清理可继续推进时返回 `K_NOT_READY`，整批保持停用。宿主持有内存并用原输入重试，并发调用共用进度，只推进剩余部分。无法确认安全的错误须报告并隔离，禁止复用 |
| 完成 | `K_OK` 确认当前 TE 负责的访问和登记已解除。宿主确认所有旧调用、业务引用及独立使用者均已结束后才能复用或归还。TE 不调用 `Free` |

**单边访问须单独确认。** TCP 等路径由提供方在执行时核验范围、方向、代次并取得引用。UB、RDMA 单边写可能绕过提供方的队列。宿主须停止交付旧位置，协调使用者停止提交和重试并确认旧操作结束。Transport 按设备与会话语义撤权和排空，SHM Transport 负责停止新访问、排空在途拷贝并解除后端映射。宿主另行确认业务直接持有的视图已停止使用。本地计数归零、对端失联、通知发出或经过固定时间均不能单独证明访问结束。无法隔离旧访问的路径不得用于要求独立撤权的场景。

**变更登记权限。** 宿主先阻断旧访问，再按完整原批次注销，成功后以新 `Permission` 重新登记并取得新代次。重新登记失败时该批保持未登记。日常分配和归还对象无需变更大块登记。迁移适配器中共享物理登记的其他逻辑成员仍在使用时，不得提前撤销底层登记。

**退出。** TE 停止对外受理后，先拒绝新授权、刷新和引用，再等待执行器交还访问引用。需要在进程内回收大块的宿主须于 `Finalize` 前完成显式注销。余下清理遵循[实例退出次序](详细设计.md#实例隔离与退出)。进程重启后本地句柄及原生记录不持久化。

##### 段内存储定位

访问方按 `targetId` 找到段，再用 `Location.locId` 解析存储实例和登记条目。目录内使用 `Location::File` 的非零 `fileId` 区分同偏移的不同文件。命名空间由条目直接定位，`member` 为 `std::monostate`。多个区间可复用同一成员的后端登记。

**按存储实例限定对端访问方向。** `RegisterStorage` 和 `RegisterMemory` 使用相同的 `Permission`。例如，Worker 用 `workerTe.RegisterStorage(storage.Describe(), Permission::RDONLY)` 登记只向对端开放读取的缓存实例，SDK 只可读取获准的文件或命名空间区间。省略 `mode` 时使用 `RDWR`。TE 取登记模式与 `StorageDesc` 各条目访问约束的交集。控制通道核验整段授权。只读条目仍然只读，同机直写、远端直连和 Worker 代写均遵守相同限制。

登记、分配与访问使用不同的标识。完整示例见[段与文件成员](#段与文件成员)。

### 4.4 模块依赖图

```mermaid
flowchart LR
    TE[TransferEngine] -->|登记与段操作| S[SegmentManager]
    X[TransferExecutor] -->|ResolveMemory| S
    S -->|Fetch| C[ControlPlane]
    C -->|授权后导出| S
    S -->|Probe| P[Platform]
    S -->|RegisterBuffer 与 UnregisterBuffer| T[Transport]
    S -.->|仅依赖公开描述| D[MemoryDesc / StorageDesc]
```

运行时双向交互由 TE 在装配时接通。控制面从提供方本地表读出快照，访问方的查询只替换自己的远端快照。任一侧都不持段表锁调用网络、宿主回调或设备接口。

### 4.5 关键数据结构

以下给出内存路径的内部字段。`SegmentSnapshot` 表示本进程使用的只读视图。跨进程只发送[控制面约定的可导出字段](ControlPlane详细设计.md#快照内容与验证)，不会发送智能指针、进程句柄或内部索引。

```cpp
/** @brief Track registration readiness, revocation and isolation while access drains. */
enum class RegistrationState { PREPARING, READY, REVOKING, ISOLATED };

/**
 * @brief Track the permissions and cleanup state of one local registration batch.
 * @note Keep the original batch identity and each backend's cleanup progress until revocation completes.
 */
struct LocalRegistration {
    RegistrationState state;
    Permission mode;                 /**< Upper bound on peer access. */
    std::vector<std::shared_ptr<const BufferDesc>> blocks;
};

/**
 * @brief Hold the immutable resources and version of one published peer segment.
 * @note Storage entries keep their original indices and effective permissions.
 */
struct SegmentSnapshot {
    std::string instanceId;           /**< Provider identity, distinct across engine instances. */
    uint64_t version;
    std::vector<std::shared_ptr<const BufferDesc>> buffers;
};

/**
 * @brief Track open references and the latest accepted snapshot for one peer.
 */
struct PeerSegment {
    SegmentID id;
    std::string peer;
    size_t opens;
    uint64_t queryEpoch;              /**< Local refresh round, never exported. */
    std::shared_ptr<const SegmentSnapshot> current;
};
```

| 类型 | 字段与校验 | 维护责任方与释放条件 |
| --- | --- | --- |
| `SegmentManager` | 一份本地段，按地址域定位登记和占位，按 `peer` 及 `SegmentID` 双向定位远端记录 | 每 TE 一个。退出时保留尚在使用的清理状态 |
| `LocalRegistration` | 每批的输入种类、原范围与属性、权限、块登记代次、逐后端准备及清理进度 | 同一批次的占位与状态一起变化，回滚或注销确认后释放 |
| `RegistrationState` | `PREPARING` 只占位，`READY` 可受理，`REVOKING` 停用并排空，`ISOLATED` 保留有风险的范围 | 状态变化与取得新引用互斥，隔离解除须有排空依据 |
| `SegmentSnapshot` | 提供方身份、实例内版本、按基址排序的描述与就绪能力。不同提供方的版本不可直接比较 | 只读发布。新请求见新版本，老请求保留原代次至完成 |
| `PeerSegment` | 非零句柄、唯一对端键、打开次数、查询轮次和当前快照。绑定授权会话，区分授权与缓存是否有效 | 最后一次关闭成功后拒绝迟到响应。重开时不复用旧 ID |

#### 状态与并发

- **本地登记。** `PREPARING → READY → REVOKING` 是正常路径。占位失败不调用插件。部分失败撤销已接管的注册任务，无法确认清理完成时转入 `ISOLATED`，其他批次继续服务。
- **获取与释放。** 解析两端时检查同代记录并取得访问引用，失败时释放临时引用。`std::shared_ptr` 只保持描述及关联状态存活，不能只凭 `use_count()` 判断设备排空。实际访问结束并交付该项终态后，执行器可释放该项引用，无需等待应用销毁 `BatchID`。
- **关闭与刷新。** 表内在同一临界区检查当前映射、代次和撤销状态。离锁后发起慢调用，回表时复核句柄、实例、轮次和授权。旧快照只能供已取得相应访问引用的操作收尾。等待者分别遵守各自截止点。

#### 属性核验与范围查找

| 核验结果 | 处理 |
| --- | --- |
| 必要的登记操作已发现可靠属性冲突 | 仅比较同一范围、地址域和设备编号体系中的同一属性。确有冲突时整批返回 `K_INVALID`，报告下标、字段和双方值。无需新增独立比对流程 |
| 基本类型或地址域无法确定 | 整批返回 `K_INVALID`，不将未知地址推定为普通 DDR |
| 仅缺少原分配设备 | 外部地址已确定为 HBM 且地址域明确时，仅排除要求预先知道设备号的路径。可独立完成原生注册的后端按实际结果判断。受管 FabricMemory 直接采用分配器给出的逻辑设备 3，即使登记线程当前设备为 7 |
| 探测器不适用或缺少可选信息 | 继续核验其他适用路径。未知地址不能推断成普通 DDR，未知 NUMA 位置不启用亲和性偏好 |
| 实际探测失败 | 返回原错误和对应范围，禁止将失败解释成不支持或用默认值掩盖 |

`SegmentManager` 为本地段和每份已校验的远端快照分别维护按基址升序排列的只读向量。本地查找同时检查就绪范围和未解除的占位。新快照的发布与对应占位的移除对查找方原子可见。查本地 `source` 时使用本实例索引，查远端 `targetOffset` 时先解析 `SegmentID`。远端数值地址不交给本机 `Platform` 探测。

1. 用 `upper_bound` 找到首个基址大于起点的记录，检查它的前驱。先排除零长度与地址溢出，再以 `offset = 起点 - 基址`、`offset < size && length <= size - offset` 判断完整覆盖。一次请求须落在同一块内。
2. 前驱未覆盖起点时还需检查后继。若起点落在空隙，但末端进入后继，仍为越界。只有与所有登记及占位完全无交集的本地普通 DDR 可走[未登记缓冲路径](#发起方缓冲的登记要求)。远端内存完全未命中时按[段刷新规则](#段引用的关闭与刷新)查新。
3. 同一批次可在同一快照中复用最近命中的记录。提交前仍须检查代次、方向及撤销状态并取得访问引用。

例如，`[0x1000, 0x2000)` 和 `[0x2000, 0x3000)` 可以相邻登记。`[0x1f00, 0x2100)` 横跨两块，`[0x0f00, 0x1100)` 从空隙进入第一块，两项均拒绝。

主机位置的压缩与查询由 [Platform 的 NUMA 提示规则](Platform详细设计.md#主机内存的-numa-提示)定义。未登记的普通主机缓冲无需构造临时 `BufferDesc`。

#### 登记结果的使用

**打开段时一次取得远端元数据。** `OpenSegment` 通过控制通道取得本次授权覆盖的全部内存描述、访问凭据及有效期。TE 核验后将描述保存在本地，关联到 `SegmentID`。此时不选路、不建立数据连接，也不导入原生资源。首次传输选中后端后才使用这些描述准备设备访问，见[远端内存段的按需导入](UB详细设计.md#远端内存段的按需导入)。

| TE 选路所需的信息 | `RegisterMemory` 取得的本地信息 | `OpenSegment` 取得的远端信息 |
| --- | --- | --- |
| 地址与边界 | 本地登记的基址、长度、地址域和对端访问模式 | 对端发布地址、授权范围、读写权限和有效期 |
| 介质与位置 | 主机内存的 NUMA 选路提示，或设备内存所属设备 | 提供方发布的相同位置属性，按远端节点的拓扑解释 |
| 后端能力 | 各个 `Transport` 对该内存的准备状态及限制 | 提供方对该范围可用的 `Transport`、访问限制及后端导出的访问凭据 |
| 有效性 | 登记实例与代次 | 提供方实例、段描述版本与成员登记代次 |

远端描述由 TE 持有。宿主交付业务地址和长度，后端私有凭据、连接和设备句柄无需交给应用。

**提交阶段才选择路径并按需建链。** `TransferSync` 和 `TransferAsync` 用 `source` 和 `length` 判断[本地缓冲的可用路径](#发起方缓冲的登记要求)，按段句柄和目标位置找到目标描述。TE 匹配两端能力，按[选路与调度](TransferExecutor详细设计.md#选路与调度)选择首个可执行的后端。只有选中的路径可以触发建链。后端复用有效连接，首次使用或连接失效时才建立连接。

### 4.6 组件接口设计

以下是 `core/` 内部的主要调用签名。[TE 入口](详细设计.md#transferengine-公开声明)填入缺省权限，向本模块显式传递 `mode`。内部接口不对应用另设入口。

```cpp
/**
 * @brief Publish registrations and resolve authorized request ranges for one engine.
 */
class SegmentManager {
public:
    /**
     * @brief Prepare and publish all blocks in one allocator snapshot.
     * @param[in] desc Complete allocator snapshot retained by the caller.
     * @param[in] mode Maximum peer access for this batch.
     * @return K_OK after publication, the original error after rollback, or K_ROLLBACK_INCOMPLETE
     *         to retain the original batch and resume cleanup through UnregisterMemory.
     */
    Status RegisterMemory(const MemoryDesc &desc, Permission mode);

    /**
     * @brief Drain and remove the original allocator registration without freeing its memory.
     * @param[in] desc Original batch or its unchanged equivalent.
     * @return K_OK after revocation or rollback, K_NOT_READY while draining, or a validation error.
     */
    Status UnregisterMemory(const MemoryDesc &desc);

    /**
     * @brief Probe and register external memory ranges as a single batch.
     * @param[in] ranges External address and byte count pairs in one batch.
     * @param[in] mode Peer access limit for all ranges.
     * @return K_OK after publication, the original error after rollback, or K_ROLLBACK_INCOMPLETE
     *         to retain all ranges and resume cleanup through UnregisterMemory.
     */
    Status RegisterMemory(const std::vector<std::pair<void *, size_t>> &ranges,
                          Permission mode);

    /**
     * @brief Drain and remove the complete external range registration.
     * @param[in] ranges All original ranges of the same registration.
     * @return K_OK after revocation or rollback, K_NOT_READY while busy, or a validation error.
     */
    Status UnregisterMemory(const std::vector<std::pair<void *, size_t>> &ranges);

    /**
     * @brief Publish the storage members and permissions of one allocator instance.
     * @param[in] desc Immutable snapshot of the storage instance.
     * @param[in] mode Peer access limit subject to member restrictions.
     * @return OK for a new or identical registration, or an error on conflict.
     */
    Status RegisterStorage(const StorageDesc &desc, Permission mode);

    /**
     * @brief Drain and remove the storage registration without freeing its allocations.
     * @param[in] desc Original snapshot or its unchanged equivalent.
     * @return OK after revocation, K_NOT_READY while draining, or an error.
     */
    Status UnregisterStorage(const StorageDesc &desc);

    /**
     * @brief Open a peer snapshot without establishing a data connection.
     * @param[in] peer Provider key resolved through the selected control channel.
     * @param[out] out Local handle valid only on success.
     * @return OK with one more open reference or an exchange or validation error.
     */
    Status OpenSegment(const std::string &peer, SegmentID &out);

    /**
     * @brief Release one open reference to the peer segment.
     * @param[in] segment Local peer handle owned by this engine.
     * @return OK after releasing one open reference or K_NOT_READY if the last is busy.
     */
    Status CloseSegment(SegmentID segment);

    /**
     * @brief Encode the current local segment for the control plane.
     * @param[out] out Full encoded local snapshot on success.
     * @return OK if export succeeded or the original encoding error.
     */
    Status ExportSegmentDesc(std::string &out) const;

    /**
     * @brief Resolve the local and target ranges or request a shared snapshot refresh.
     * @param[in] request One original memory request with a validated byte range.
     * @param[out] source Local access reference, empty for unregistered host memory.
     * @param[out] target Required access reference on success.
     * @param[out] refresh True only if the caller must await a shared refresh.
     * @return OK with both ranges checked or an item-specific status.
     */
    Status ResolveMemory(const Request &request,
                         std::shared_ptr<const BufferDesc> &source,
                         std::shared_ptr<const BufferDesc> &target,
                         bool &refresh);
};
```

| 接口 | 调用关系与时机 | 返回与所有权 |
| --- | --- | --- |
| `RegisterMemory / UnregisterMemory` | TE 转交宿主的完整批次，锁外调用 Platform 和 Transport | 宿主保有大块。原生登记归后端，解除前由本模块保存相应记录 |
| `RegisterStorage / UnregisterStorage` | TE 转交实例快照，段管理按登记实例及代次匹配 | 新分配的具体成员按请求解析，注销不回收分配器空间 |
| `OpenSegment / CloseSegment` | TE 在显式打开时等待完整结果。关闭不调整其他实例或提供方的登记 | 每次成功打开取得一份引用，关闭失败不消费引用 |
| `ExportSegmentDesc` | TE 或已授权的控制入口取得可发布快照 | 成功后调用方持有输出字节串。控制层负责与会话绑定 |
| `ResolveMemory` | 执行器按原请求解析两端。此调用不阻塞等待控制 RPC | 仅 `K_OK` 交接描述，失败时两个输出均为空。仅 `K_NOT_READY` 且 `refresh=true` 时内部等待查新。占位命中返回 `K_NOT_READY` 且 `refresh=false`，立即结算该项 |

刷新唤醒后按同一批次和原下标重查，先检查取消和截止点。超过[本项查新次数](#段引用的关闭与刷新)仍未覆盖该范围时结束该项，不能每次重查都重新发起控制请求。

## 5. 对外接口

### 5.1 调用接口

| 使用者与频率 | TransferEngine 入口与输入 | 结果与并发约束 |
| --- | --- | --- |
| 内存持有者，初始化或扩容时 | `RegisterMemory(desc, mode)` 或 `RegisterMemory(ranges, mode)` | 返回整批登记状态。整批成功后才可发布，不能按 KV 逐项重复登记 |
| 内存持有者，撤销原批次时 | `UnregisterMemory(desc)` 或 `UnregisterMemory(ranges)` | 返回撤销状态。注销未完成时保留原内存 |
| 存储持有者，按实例登记与注销 | `RegisterStorage(desc, mode)`、`UnregisterStorage(desc)` | 返回实例操作状态。使用同一实例的等价描述，注销不回收业务分配 |
| 访问方，显式打开或关闭时 | `OpenSegment(peer, out)`、`CloseSegment(segment)` | 成功打开取得本地 `SegmentID`。重复打开须配对关闭，失败的关闭不消费引用 |
| 提供方，授权查询时 | `ExportSegmentDesc(out)` | TE 调用段管理模块的只读方法，成功后由宿主交付完整编码，见[交付示例](ControlPlane详细设计.md#51-调用接口) |

`SegmentManager::ResolveMemory(request, source, target, refresh)` 只供执行器在内存请求解析时调用。输出与查新条件见[组件接口设计](#46-组件接口设计)。后端通过 [`GetRequest`](Transport详细设计.md#资源描述位置和有效期) 读取已解析结果。

<details>
<summary>登记已有地址并同步读取一次 · C++</summary>

调用方已经打开源段并核对授权，`dst` 指向尚未登记的可写内存。示例复用[批量提交与等待示例](详细设计.md#批量提交与等待示例)中的 `ReadIntoBuffer`。频繁传输时，登记和注销可以移到循环之外。

```cpp
/**
 * @brief Register the destination, read the remote range and unregister the destination.
 * @param[in] te Ready local engine.
 * @param[in] segment Open segment of the provider.
 * @param[in] address Authorized remote source address.
 * @param[in] dst Unregistered local destination, valid through unregistration.
 * @param[in] size Number of bytes to register and read.
 * @param[out] result Empty on registration failure, otherwise the transfer result.
 * @return Registration error or final unregistration status.
 */
Status RegisterAndRead(TransferEngine &te, SegmentID segment, uint64_t address,
                       void *dst, size_t size, std::optional<TransferResult> &result)
{
    result.reset();
    const std::vector<std::pair<void *, size_t>> ranges{{dst, size}};
    auto status = te.RegisterMemory(ranges);
    if (!status.IsOk()) {
        return status;
    }
    result = ReadIntoBuffer(te, segment, address, size, dst);
    return te.UnregisterMemory(ranges);
}
```

`result` 为空时返回登记错误。否则，`result` 保存传输结果，返回值表示注销状态。调用方分别检查两者。注销未完成时仅重试注销，不能重放传输。

</details>

<details>
<summary>向已经预留的文件区间异步写入 · C++</summary>

发起方已登记源内存，持有目标段的访问权。双方保持待写数据和目标区间有效。`location` 选定成员，`offset` 从文件或命名空间起点计算，`size` 为本次写入的字节数。单对象文件、容器文件和 NVMe 命名空间使用相同代码。

```cpp
/**
 * @brief Submit a write to the selected storage member.
 * @param[in] te Ready local engine.
 * @param[in] src Local source, retained until the operation stops.
 * @param[in] segment Open segment of the provider.
 * @param[in] location Authorized storage member.
 * @param[in] offset Absolute byte offset within the member.
 * @param[in] size Number of bytes to write.
 * @param[out] batchId Local handle for the accepted batch.
 * @param[out] requestIds Original request indices on acceptance.
 * @return Submission status, independent of transfer completion.
 */
Status StartWrite(TransferEngine &te, void *src, SegmentID segment,
                  const Location &location, uint64_t offset, size_t size,
                  BatchID &batchId, std::vector<RequestID> &requestIds)
{
    Request req{Request::OpCode::WRITE, src, segment, offset, size};
    req.location = location;
    return te.TransferAsync({req}, batchId, requestIds);
}
```

整批拒绝时，宿主可以解除为本次尝试取得的占用。受理后通过 `te.Wait(batchId, requestIds[0])` 等待写入。仅当该项成功且满足业务条件时才可发布。仍在途时保留源缓冲和预留区间。归还空间由原分配方负责。

</details>

### 5.2 部署与初始化参数

模块不单独读取配置。每个 TE 维护独立的表，控制模式与地址沿用 [TE 配置](详细设计.md#52-部署与初始化参数)。登记时的 `Permission` 默认为 `RDWR`，每一批次统一生效。内存布局来自 `MemoryDesc` 或外部范围，存储布局来自 `StorageDesc`。

### 5.3 环境变量

本模块无独立环境变量。设备运行环境由插件按各自依赖检查。

## 6. 约束与风险

### 6.1 约束

| 约束 | 违反时的影响 | 责任方 |
| --- | --- | --- |
| 一个请求不能跨越两个独立大块 | 无法保证同一登记、权限及设备访问条件 | 段管理器校验两端，调用方拆分不连续范围 |
| 同一批次的有效权限不能扩张 | 旧授权可能被错误复用 | 提供方撤销旧登记后再登记，访问方更新授权 |
| 停止旧业务提交并排空旧访问后才允许同址复用 | 迟到写可能改动新对象 | 宿主保有对象与版本引用，TE 负责传输结束语义 |

### 6.2 性能与资源上限

**每个请求的范围解析位于性能关键路径。** 执行器按批次复用已有描述，Transport 在 `Query`、`Submit` 和分片时借用已解析结果。后台查新只阻塞依赖该范围的请求。

| 阶段 | 成本与边界 | 观测及验收 |
| --- | --- | --- |
| 登记 `B` 块 | 批内排序 `O(B log B)`。候选后端数为 `T` 时最多核验 `B × T` 个块与后端组合，原生注册次数取决于设备绑定 | 统计登记耗时、锁页字节、各后端实际注册次数和回滚次数 |
| 执行 `N` 项 | 每个有序索引有 `R` 条记录时，单端二分查找 `O(log R)`，连续命中同一块可复用最近记录。仍须取得访问引用 | 稳态已命中请求新增控制 RPC、平台探测、按分片查表次数均为 0 |
| 新增和刷新 | 同一段并发未命中合并一轮，晚到请求按条件最多补查一次。新旧快照在在途访问期间可能并存 | 分别统计合并前的未命中、实际查询数、在途旧版本和等待时长。回收不得依赖用户结果句柄 |

### 6.3 风险与诊断

| 触发条件 | 诊断信息 | 故障处理与恢复 |
| --- | --- | --- |
| 后端准备或回滚失败 | 记录登记批次内下标、范围长度、后端、准备或清理阶段和原始错误 | 撤销本批新增注册，清理未确认时隔离。不能用其他后端成功掩盖错误 |
| 同址重启、迟到响应 | 关联本地句柄、实例变化、快照版本、刷新轮次和失效原因 | 拒绝过期响应，停用旧凭据和连接，重新核验后才恢复 |
| 关闭或注销长期遇忙 | 区分打开引用、在途请求、后端撤权及设备排空 | 记录未结束的阶段并保留关联资源。宿主按原输入重试，超时不构成已停止访问的证据 |

日志沿用 TE 的 [TraceID 和日志入口](详细设计.md#追踪与日志)，不记录密钥、后端凭据或完整导出描述。

## 7. 落地步骤

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | 双端 TE | 本地登记、完整快照、句柄、引用和有序索引 | 模拟后端、两种控制模式 | IT1～IT4，包含模拟存储成员 |
| P1 | 设备接入 | 已知属性复用、按块注册、原生撤权与重建 | Platform 与设备后端 | 注入绑定失败可回滚，保留对象重建后使用新凭据 |
| 后端专项 | 单边访问 | 并发查表与设备排空联调 | 实际设备和会话 | 旧操作不能触及新分配 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `segment_range_test.cpp` | 范围与占位 | 零长度、整数边界、相邻块、包含冲突、空隙和登记占位 | 范围判定所有分支。合法相邻允许登记，跨块拒绝，准备中禁止按普通 DDR 使用 | 登记区间的相交与边界分类 |
| `segment_reference_test.cpp` | 句柄引用 | 重复打开、忙时关闭、关闭后重开、不同实例复用数值地址 | 核对每次打开、关闭的引用变化及不同实例句柄隔离。最后关闭成功后旧 ID 永久无效 | 首次打开、复用、忙时关闭及最后关闭 |
| `segment_refresh_test.cpp` | 合并查新 | 刷新中再次未命中、请求先后超时、替换快照后迟到响应 | 覆盖所有合并、补查和拒绝分支，不重置单项时限 | 同轮、补查、超时与失效分支 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 1 | 同一进程先后登记两批大块 | 在第二批第 4 块注入原生登记失败 | 新批不发布，旧批可用，无法确认清理时返回 `K_ROLLBACK_INCOMPLETE`。原池有效，按完整输入继续清理，重试不重复撤销已完成部分 |
| IT2 | UC2，目标 1、3 | 打开包含多个登记的段，分别访问内存和模拟存储 | 先读再写，交换允许的方向 | 各受限范围只允许获准方向，打开时不建数据连接 |
| IT3 | UC3，目标 5 | 提供方增加大块，访问方继续使用已打开段 | 并发未命中后重建提供方，保留相同控制地址及数据地址 | 同轮查询合并，沿用原句柄、更新实例与授权，不沿用旧凭据 |
| IT4 | UC4，目标 1、5 | 访问方持有段引用，提供方保留原登记 | 有一项在途时分别触发最后关闭和注销 | 两者均可返回忙。前者保留打开状态，后者拒绝新访问 |

#### 段访问与授权测试

1. **同段混合读写。** 使用两种控制通道分别验证一次打开、一个句柄、多个内存与存储成员。覆盖同偏移不同文件、内存地址歧义、越界和无权限请求。用同一段内可写内存及只读存储验证权限按范围生效，交付新位置不能增加写权限。
2. **独立撤销。** 撤销一个文件的授权，验证同一句柄下其他已授权的内存仍可访问。重复打开后逐次关闭，最后一次关闭遇到在途访问时应返回 `K_NOT_READY`，排空后重试成功。首次打开超时或描述版本不兼容时不得留下有效句柄。
3. **同址重启。** A 重启后复用控制地址、内存地址和文件成员号。B 保持段引用并提交新请求，验证 TE 停用旧凭据和连接，取得新授权后沿用原 `SegmentID`。让新 A 拒绝授权，验证请求失败且没有数据投递。再模拟控制地址改变，验证旧句柄不会自动指向新地址。
4. **资源寿命。** 在同一分配上持有一项异步传输和一个独立视图。传输排空后可关闭 TE 段句柄，归还视图并解除其他占用前仍不能复用原分配。
5. **嵌入式交换。** 两个 SDK 使用相同 IP、端口 0 和相同数值地址，按不同认证会话分别写回。检查快照先于新位置交付，无反向拨号。注入回调逾期、重复键、超大整数精度损失、无效权限与未知格式，验证不发布错误快照、不增加引用。
6. **并发查新。** 同段新增内存时并发提交，验证查询合并、晚到项最多补查一次、有效命中不等待。短时限项到期不影响其他项，迟到响应不能覆盖同址新实例。最后关闭遇忙后仍可重开，成功关闭再打开取得新 ID。
7. **撤权与注销。** 在查询、受理、原生投递和完成交付阶段分别发起注销。验证停用范围不能按未登记 DDR 访问，独立批次仍可提交。模拟单边写绕过本地队列，确认旧访问停止后才允许复用。只读重登记不接受旧写入。
8. **范围和位置。** 对照逐项扫描核对相邻、包含、跨界、空隙和溢出。原分配设备与当前线程设备不同仍按前者登记，分配事实确有冲突则整批失败。验证 NUMA 压缩前后总长度一致、最多 128 桶、两类平票以及分片跨桶选择。

### 8.3 性能与恢复验证

固定总容量、对象大小和并发度，分别测单块连续命中、多块随机命中和新增大块后的并发未命中。对比现有 Worker 的吞吐和端到端平均、P99、P99.99、PMax 时延，结合 6.2 的事件计数定位额外开销。恢复测试要求旧快照、注册、在途访问引用按代次释放。设备排空与原生注册次数以实机为准。

## 附录 A 存储登记与访问示例

### 段与文件成员

#### 登记、打开与对象分配

以 SDK 写入 Worker 管理的 SSD 为例。Worker 通过 `StorageAllocator::Create(type, capacity, extraArgs, out)` 创建分配器，具体实现解析 JSON 配置。初始化完成后，`storage.Describe()` 直接返回 `StorageDesc`。TE 持有该描述的不可变副本，自行维护登记代次和后端能力。

| 时机 | 提供方 Worker | 访问方 SDK |
| --- | --- | --- |
| 资源登记 | 导出[存储实例描述](../allocator/StorageAllocator详细设计.md#创建实例与登记)，调用 `workerTe.RegisterStorage(desc)`。需要代写时由 Worker 准备并登记中转区 | 通过 `sdkTe.RegisterMemory` 登记发送缓冲 |
| `OpenSegment` | 核验访问方身份与整段授权，交付包含各登记有效权限的快照 | 取得 `workerSeg`，将获准的存储描述和权限缓存在该段内。无需重复登记 Worker 的存储 |
| `Create` | 在已开放的可写范围内选择位置并保留原分配。返回预留标识和有效区间 | 从响应取得 `Location` 和获准范围。新文件位于已开放的目录内时沿用原句柄，区间不改变读写权限 |
| `TransferSync / TransferAsync` | 保持原分配有效。代写时 Worker 提供已登记的中转槽，Worker TE 执行存储 I/O | SDK 在有效预留内提交请求。SDK TE 根据 `workerSeg`、`location` 和本地内存范围选路，逐项报告结果 |
| `Publish` 或放弃 | 按预留标识核对版本、授权和完成情况，确认旧写入停止后发布或回收 | 仅在完整写入后申请发布。结果未知时保留并核对同一次预留 |

提供方只导出 `StorageDesc` 中获准共享的信息，并补充本机的候选后端及访问限制。`OpenSegment` 校验提供方实例、登记代次和授权，缓存下列元数据。涉及可达性的描述是候选能力，最终可执行性由实际执行节点核验。

| 范围 | 打开段时交换 | 每次分配或首次访问时补充 |
| --- | --- | --- |
| 存储实例 | 供 TE 核验的实例身份和内部编号、各条目原编号、类型、可访问范围、权限、登记代次及候选后端 | 具体位置和有效长度。预留标识由 DataSystem 管理 |
| 本地文件 | 获准的根目录标识、命名规则、同机访问条件、文件 I/O 限制及中转能力 | 目录内的 `fileId` 和授权区间。选定路径后核验并打开或复用本进程句柄 |
| NVMe | 子系统 NQN、NSID、稳定身份、逻辑块大小、授权窗口及获准访问的路径 | 按本次偏移和长度校验对齐。选中后连接或复用控制器，复核设备身份和几何参数 |
| 内存 | [内存登记描述](#登记和注销已有内存)中的地址、介质、拓扑、读写权限和候选能力 | 本次对象或中转槽的地址和长度 |

打开段不扫描目录，不为每个候选后端开文件、连接设备或预留对象空间。新建文件或新分配的区间落在已开放范围内时可复用段句柄。新增存储实例或权限变化按[段引用的关闭与刷新](#段引用的关闭与刷新)处理。

**登记。** 同一 TE 对同一实例重复登记等价描述且权限模式相同时，结果幂等。描述为空、范围或模式无效、同一实例的描述或模式冲突时返回 `K_INVALID`，已有登记保持不变。登记失败回滚新增状态。

**注销。** 调用 `UnregisterStorage(desc)` 时可传登记时的描述、它的副本，或同一实例再次调用 `Describe()` 得到的等价描述。TE 按描述中封装的实例身份和登记内容匹配，忽略 C++ 对象地址。分配或归还单个区间不改变实例描述。未登记或描述不匹配时返回 `K_INVALID`，已有登记保持不变。匹配后 TE 停止接收该实例的新访问并撤销发布。若仍有访问在途，返回 `K_NOT_READY`，宿主保持资源有效并在排空后用同一描述重试。注销成功只解除本机 TE 的登记，原分配仍由宿主管理。

**访问本实例的 SSD。** 对应[分配器协作示例](概要设计.md#与内存和-ssd-分配器协作)，A 将已登记的内存 `src` 中的 64 MiB 写入自己管理的存储。`location` 指向第二块盘上的文件，分配起点为文件内 12 MiB。访问本实例使用 `LOCAL_SEGMENT`。

```cpp
Request req{Request::OpCode::WRITE, src, LOCAL_SEGMENT, 12 * 1024 * 1024, 64 * 1024 * 1024};
req.location = location;
auto result = te.TransferSync({req});
```

#### 实例登记与成员复用

`StorageDesc` 描述分配器已经管理的范围。`FileDesc` 是执行方 TE 提供给后端的具体文件或块设备描述。以下示例在同一个执行 TE、相同登记代次和兼容权限下比较复用范围。

| 存储实例 | 业务交付的位置 | 执行方 TE 解析的成员 |
| --- | --- | --- |
| S1 管理两块盘，尚未分配文件 | 无 | 已有一份 `StorageDesc`，此时无需构造 `FileDesc` |
| S1 管理的两个目录下各有一个 `bucket_42.data` | A、B 在第一块盘的文件中，C 在第二块盘的文件中 | 三笔 `Allocation` 对应两个 `Location`。A 和 B 共用同一文件的 `FileDesc`，C 使用另一份描述 |
| S2 管理两个 NVMe 命名空间 | D、E 位于第一个窗口的不同偏移，F 位于第二个窗口 | D、E 可共用一个 `BLOCK_DEVICE` 成员，F 使用另一个成员。通过不同路径访问同一命名空间时，后端分别管理连接和队列 |

发现文件缺失或成员映射冲突时，TE 停止使用受影响的记录，其他有效成员和根目录登记可继续使用。即便实例只对应一个成员，`FileDesc` 中的段句柄、登记代次和可访问性仍由执行方 TE 确定。不同进程各自维护本机描述。执行端的 Transport 自行决定原生句柄的复用与释放。保留 `FileDesc` 时，底层文件可以处于关闭状态。参见[后端资源描述](Transport详细设计.md#资源描述位置和有效期)。

#### 从 Request 到文件或块命令

1. **确定资源。** 先读取 `location.locId` 最高 4 位的格式版本，未知版本直接拒绝。按[对应版本的布局](../allocator/StorageAllocator详细设计.md#分配结果与存储成员)校验保留位并解析实例编号和条目编号，再在 `request.targetId` 指向的段中查找匹配的描述。目录条目要求 `member` 为 `Location::File` 且 `fileId` 非零，命名空间条目要求 `member` 为 `std::monostate`。核对提供方、实例代次、受管目录与文件编号或命名空间身份，并按段内已确认的权限校验方向。缺少匹配项时拒绝访问，禁止改查其他段或本机同名文件。
2. **确定范围。** `request.targetOffset` 从文件或整个命名空间起点计算。先验证 `request.targetOffset >= file.baseOffset`，再计算 `delta = request.targetOffset - file.baseOffset`。要求 `length > 0`、`delta <= file.capacity`、`length <= file.capacity - delta`，同时检查绝对位置计算溢出和本次授权范围。TE 无需知道原始分配的起点。
3. **筛选后端。** 依据登记和执行位置解析 `FileDesc`，根据 `source` 和长度找到 `BufferDesc`。TE 用 `Query` 只读检查方向、内存类型、设备可达性、实际偏移、长度和对齐。登记阶段只能确定候选能力。需要补充静态属性时在 `Query` 外准备本地信息，不逐个连接候选后端。
4. **准备并提交。** TE 准备或复用本地登记，为选中的实例按需建批。`Submit` 快速返回逐项受理结果。后端取得所需文件句柄、命名空间或队列并异步执行。TE 通过 `GetTransferStatus` 确认访问结束和数据可见。详见[位置换算](Transport详细设计.md#位置换算)。

**文件。** 本地盘登记覆盖一组由 `StorageAllocator` 独占管理的缓存目录。例如，`locId` 指向实例 S1 的第二个目录，`fileId` 为 42。TE 在这个目录内按登记的命名规则解析到 `bucket_42.data`。同机直写时由 SDK 端映射到获准访问的目录，代写时由 Worker 端在本机解析。两者都只打开已有文件，检查受管目录边界、成员映射、登记代次与访问权限。目标缺失时返回 `K_NOT_FOUND`，不得创建、截断文件或改用其他目录的同名文件。

**文件身份核验。** 目录内的文件编号由分配器生成，删除后不复用。传输契约以[目录独占和编号规则](../allocator/StorageAllocator详细设计.md#分配结果与存储成员)为前提。Transport 可以对实际打开的句柄增加身份核验，发现不匹配时须在读写前拒绝该项。通用接口不保证识别绕过分配器的任意同名替换。并发请求如何共享句柄见[文件与设备句柄的复用](Transport详细设计.md#文件与设备句柄的复用)。

**命名空间。** 一个实例可登记多个命名空间窗口。`locId` 中的 `entryIndex` 选择窗口，`Request.targetOffset` 从整个命名空间的起点计算。块后端根据登记核验命名空间身份和逻辑块大小。NVMe-oF 是访问同一命名空间的一种方式。普通文件的字节偏移不能直接换成磁盘 LBA。

**授权与错误。** 业务层按版本和分配代次固定空间，只向访问方交付获准区间。区间来自提供方 `StorageAllocator` 的有效分配，可由本地应用持有或由对端交付。`Location` 的副本不授予归还权。持有位置本身不能代替执行方的权限检查。直接访问必须受存储本身的访问控制或可信执行环境约束。校验失败按[批次与受理](TransferExecutor详细设计.md#批次与受理)和[错误处理](详细设计.md#错误处理)报告。
