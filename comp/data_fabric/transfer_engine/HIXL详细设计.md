# HIXL Transport 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，核对公开接口、协作流程与验收条件 |
| 阶段 | P1 HIXL 插件开发、设备验证及 DataSystem 接入 |
| 前置 | [TransferEngine 详细设计](详细设计.md) · [Transport 接口契约](Transport详细设计.md) · [FabricMem 多设备分配](../allocator/BufferAllocator详细设计.md#fabricmem-多设备分配) |

## 1. 需求背景与目标

SDK 从 Worker 读取权重或 KV 到 Ascend HBM 时，主机大块的分配设备决定可用的服务引擎。同一批请求可能跨越多个引擎，同一原生任务也可能覆盖多个原下标。`HixlTransport` 复用现有分块和引擎绑定策略，独立维护连接及原生异步组，使执行器可以分别确认每个区间的可见性和访问结束时间。

| 序号 | 目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 调用方给出地址、段和长度即可读取，服务引擎选择与连接在插件内部完成 | 设备联调 |
| 2 | 多个入口复用同一实现 | Worker 和独立应用复用登记与访问流程，原有配置下的引擎数、绑定和选路保持一致 | DataSystem 接入 |
| 4 | 后端独立扩展 | 一次原生异步提交可关联多项请求，TE 逐项取得结果，无需接触原生句柄 | 插件开发 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 定义 | 生命周期 |
| --- | --- | --- |
| FabricMemory | 按 Ascend 设备分配的主机内存，服务端按块登记 | 由分配方持有，可跨 TE 实例保留 |
| 服务引擎 | HIXL 在指定逻辑设备上提供数据访问的原生实例 | 按配置启动，解除其登记后释放 |
| 登记代次 | 某个服务实例发布物理登记的版本依据 | 同实例内比较。重启后须核验实例身份 |
| 原生任务 | 同组成员一次原生执行所用的描述、截止点和连接信息 | 受理后构建，保留到访问结束并保存逐项结果 |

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
    class H,A,L,E,S,C,X,P,T,IS,IT,IU normal
    class IX focus
```

深色标出 **HIXL**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

`HixlTransport` 在 TE 的数据面执行设备直达能力检查、原生登记、引擎选择、异步读写与故障隔离。服务端导出获准的服务地址和登记属性，发起端使用已解析的两端范围选择服务引擎。设备上下文、设备编号映射、连接和原生完成处理都留在本插件。

### 2.3 协作方职责

| 方向 | 协作方 | 分工 |
| --- | --- | --- |
| 上游 | Worker、SDK 或独立应用 | 通过 TE 提交配置和操作，保留对象使用权。分配方持有内存和运行时依赖 |
| 上游 | [SegmentManager](SegmentManager详细设计.md) | 以 `BufferDesc` 核验本地登记，发布或缓存授权描述。插件按权限返回可导出的属性 |
| 上游 | [TransferExecutor](TransferExecutor详细设计.md) | 传入 `BatchID` 和原下标，消费逐项受理决定和结果，处理等待与选路 |
| 下游 | HIXL、ACL 及设备运行环境 | 绑定上下文，核验协议配置，提供引擎、注册、连接、投递与完成能力。原生错误由插件保留 |

## 3. 典型使用场景（UseCase）

### 3.1 从 Worker 的多块 FabricMemory 读入 SDK 的 HBM

```mermaid
flowchart LR
    W["Worker"] -->|"登记多块主机内存"| A["服务端 TE"]
    S["SDK"] -->|"登记 HBM，打开段，提交 READ"| B["发起端 TE"]
    B -->|"按授权范围访问"| A
    A -->|"通过 HIXL 从 DDR 读入 HBM"| B
    B -->|"逐项返回结果"| S
```

| 操作 | 前提 | 成功结果 | 调用方的失败处理 |
| --- | --- | --- | --- |
| Worker 准备缓存 | 配置、有序设备列表和容量有效 | 所有必需引擎就绪，所有大块按规则绑定并发布 | 保留尚未解除登记的内存，报告未就绪 |
| SDK 读取多个对象 | 已打开段，目标缓冲互不冲突，双方保留对象 | 每个成功项的全部字节在对应 HBM 范围可见 | 仅消费成功项，等待仍在途的项，保留其依赖资源 |
| Worker 保留缓存重建 TE | 已停止旧访问，分配方持有有效映射 | 重建登记并重新发布，旧设备句柄不再使用 | 未确认注销时保留旧实例及内存，排空后重试 |

### 3.2 独立应用拉取权重与故障隔离

```mermaid
flowchart LR
    A["权重提供进程"] -->|登记主机大块| P["提供方 HixlTransport"]
    B["推理进程"] -->|登记 HBM| Q["访问方 HixlTransport"]
    Q -->|按授权读取| P
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 独立部署 | 两端各自初始化 TE，提供方登记现有大块，访问方打开段并提交多个 `READ` | 沿用设备归属与引擎绑定。应用按原请求编号读取结果，无需传入引擎标识 | 必要绑定失败时该批登记不发布，分配方持有尚未安全注销的内存 |
| 多组并行 | 两组请求分别访问不同服务引擎，接收范围互不重叠 | 独立完成的组可先交付，成功项的 HBM 数据可见 | 访问未确认结束的组保持在途并隔离关联资源，不覆盖其他组的结果 |
| 保留大块重建 | 应用持有有效分配，旧实例已排空并解除登记 | 新实例按相同归属重新登记并导出新属性 | 禁止用旧连接或旧设备句柄处理重建后的访问 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker、独立应用 | 启动、绑定、注销后重建 | 2 | [逐块登记并核验完整绑定集合](#大块登记与访问) | IT1 |
| UC2 | SDK | 多项读取按服务引擎合批 | 1、4 | [目标引擎选取与原下标关联](#构造任务与管理连接) | IT2 |
| UC3 | TE 执行器 | 一组异常，另一组可用 | 4 | [隔离受影响访问，独立保存可交付结果](#hixl-故障隔离与逐项结果) | IT3 |

## 4. 方案设计

### 4.1 类图

公开成员按 [`hixl_transport.h`](../api/transfer_engine/transport/hixl/hixl_transport.h) 的声明顺序排列。图中 `+` 表示 `public`。`HixlTransport` 为 `final` 类，构造函数为 `explicit`，析构函数及图中 11 个操作均覆盖 [`Transport`](Transport详细设计.md#41-类图) 的虚函数。`RegisterBuffer` 的 `attrs` 默认值为 `nullptr`。文件接口 `RegisterFile`、`UnregisterFile` 沿用基类默认实现，返回 `K_NOT_SUPPORTED`。

#### 后端公开接口

```mermaid
classDiagram
    direction TB
    class HixlTransport {
        +HixlTransport(const std::string &configJson)
        +~HixlTransport()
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
    Transport <|-- HixlTransport
```

#### 后端内部协作关系

```mermaid
classDiagram
    direction TB
    HixlTransport --> HixlTransferExecutor : 设备执行
    HixlTransport ..> HixlBatch : 按批次槽访问
    HixlBatch *-- HixlGroup : 兼容组
    HixlGroup *-- HixlTransferTask
    HixlGroup --> HixlTransferResult
    HixlTransferTask --> HixlOp
    HixlTransferExecutor --> HixlOptions
    HixlOptions --> HixlMode
    HixlTransferExecutor *-- Region : regions_
    HixlTransferExecutor *-- Connection : connections_
    HixlTransferExecutor ..> HixlTransferTask
```

### 4.2 开发视图

模块声明见 [`hixl_transport.h`](../api/transfer_engine/transport/hixl/hixl_transport.h)。覆盖的接口遵循 [`transport.h`](../api/transfer_engine/transport/transport.h) 的入参、出参与完成约定。

`transfer_engine/transport/hixl/hixl_transport.h` 声明 `HixlTransport`，`hixl_transport.cpp` 实现接口与插件导出。设备执行逻辑由插件内的 `HixlTransferExecutor` 承担。`BUILD_ASCEND` 构建 `te_plugins/libtransport_hixl.so`，由 [Plugin](../plugin/详细设计.md) 按需加载。设备运行环境提供 CANN 和 HIXL。插件导出示意如下。

```cpp
DS_EXPORT_PLUGIN(TransportFactory, "hixl", HixlTransport, AutoIfDevice("/dev/davinci[0-9]*"));
```

远端 Host 与本地 Ascend Device 示例适配 `src/datasystem/common/transfer/hixl/` 下的 `hixl_transport.cpp` 和 `hixl_transfer_executor.{h,cpp}`。`src/datasystem/common/rdma/npu/hixl_plugin_api.h` 定义底层插件接口。本例复用设备选择、登记和隔离逻辑，优先通过原生 `TransferAsync` 提交，由插件推进完成状态。设备间读取另可参考 `transfer_engine/src/internal/backend/ascend/ascend_backend.cpp` 中的 `RegisterLocalMemory` 和 `TransferSyncRead`，该读接口不能直接推导出写能力。

### 4.3 关键交互

#### UC1　启动与登记

```mermaid
sequenceDiagram
    participant W as Worker
    participant T as TransferEngine
    participant A as BufferAllocator
    participant S as SegmentManager
    participant H as HixlTransport
    participant X as HixlTransferExecutor
    W->>T: Initialize()
    T->>H: Start
    H->>X: Init
    loop HixlOptions.devices 的每个设备
        X->>X: InitEngine(device)
    end
    T-->>W: HccsFabricMem 就绪
    W->>A: Create
    W->>A: Describe()
    A-->>W: MemoryDesc
    W->>T: RegisterMemory(desc)
    T->>S: 核验全部大块
    loop 每个 MemoryDesc.Block
        S->>H: RegisterBuffer
        H->>X: RegisterRegion，按绑定规则写入 Region.handles
    end
    alt 缺少必需的绑定
        H->>X: 撤销失败块的新增句柄
        S->>H: UnregisterBuffer 回滚先前成功块的新增登记
        T-->>W: 登记失败，保留内存
    else 全部完成
        S->>S: 发布经授权的服务地址和登记代次
        T-->>W: 可对外提供访问
    end
```

图中将登记与回滚分别画成一个逻辑步骤。原生准备或解除登记尚未完成时，插件返回 `K_NOT_READY`，TE 保存原始描述并按原参数重试。等待设备和排空访问由后端内部推进。若 TE 返回 `K_ROLLBACK_INCOMPLETE`，Worker 保留原池和 TE，按[完整登记批次继续注销](SegmentManager详细设计.md#登记和注销已有内存)。

#### 引擎与内存的归属

独立应用和 DataSystem Worker 使用同一条 HIXL 接入路径。Worker 的 HIXL Transport 创建服务引擎，兼容的 SDK 客户端按进程复用设备引擎。各 Transport 管理本实例的登记、连接使用权和在途操作。Worker 只向 TE 提交内存描述。

| 资源 | 所有者 | 生命周期 |
| --- | --- | --- |
| FabricMemory 大块 | `BufferAllocator` 或提供外部映射的应用 | 分配方保持映射和所需的运行时环境有效。所有登记和访问结束后由分配方释放 |
| 引擎与注册句柄 | HIXL Transport | `Start` 按配置创建设备引擎。`RegisterBuffer` 在本实例的引擎上注册，`UnregisterBuffer` 通过原引擎注销。退出时先解除相关登记，再释放引擎引用。最后一个使用者负责销毁引擎 |
| 对象使用权 | Worker 或独立应用 | 保证传输期间对象有效。归还池内对象时保留底层大块登记 |

ADXL 的 `AdxlEngine::MallocMem` 和 `FreeMem` 是静态接口。分配依赖 ACL 设备上下文和进程级虚拟内存管理器，分配时的设备影响主机内存的 NUMA 位置。分配方持有运行时依赖。只要这些大块仍有效，退出最后一个 HIXL Transport 也不能关闭它们依赖的运行时。

**当前 DataSystem 的冷启动顺序。** Worker 调用 `te.Initialize()`，由 HIXL Transport 在 `Start` 阶段按 `HccsFabricMem` 配置准备运行时和全部引擎。确认该模式就绪后，Worker 才调用 `BufferAllocator::Create`。仅启动其他 Transport 无法满足分配前提。分配器不额外创建 HIXL 引擎。此顺序仅适用于依赖 HIXL 初始化运行时的路径。

#### 大块登记与访问

1. **准备描述。** Worker 通过 [BufferAllocator](../allocator/BufferAllocator详细设计.md#fabricmem-多设备分配) 按设备准备大块，调用一次 `te.RegisterMemory(memory.Describe())`。TE 逐块核验 `MemoryDesc::Block`，为各块生成 `BufferDesc`。直接提供外部映射的应用可调用 `te.RegisterMemory({{addr, size}})`，TE 按需补充探测。
2. **登记本地内存。** HIXL 的 `RegisterBuffer` 核验映射基址、长度、来源和设备访问条件。对于 ADXL 分配的主机内存，在选定引擎上调用 `RegisterMem(desc, MEM_HOST, handle)`。外部映射须按目标 SDK 和分配方式验证注册类型与导出能力。通过 `aclrtMemRetainAllocationHandle` 获取物理句柄时必须使用原映射基址。
3. **保存登记。** 后端按大块记录基址、长度、分配设备及每个成功注册的引擎和句柄。原生句柄只留在本实例。TE 确认整批满足登记要求后，按授权发布访问所需的服务地址和登记代次。若整批失败，撤销本批新增登记，原内存仍由分配方持有。
4. **复用登记。** 读取方登记本地 HBM，打开段取得授权描述。首次传输选中 HIXL 后，后端才建立或复用连接。FabricMem 客户端可按原生接口要求省略显式设备注册。同一大块中的多个对象共用已有登记。按地址查找时须保证整个范围落在同一条有效记录内，取得访问引用与注销互斥。相邻大块也不能合并登记。
5. **注销和重建。** Worker 停止旧访问和重试，撤销旧段的相关授权，排空后以原快照调用 `UnregisterMemory`。返回 `K_NOT_READY` 时保留旧 TE 和整批内存，排空后原样重试。注销成功后再退出旧实例。Worker 保留原分配器、运行时依赖及缓存对象。新 TE 初始化后按原快照和权限重新登记，发布新描述。如果 `peer` 不变，访问方保留现有 `SegmentID` 和打开引用，按[段刷新规则](SegmentManager详细设计.md#段引用的关闭与刷新)重新核验授权。`peer` 改变或访问方自身重建时才需显式重新打开。即使地址相同，也不能复用旧注册句柄和连接。
6. **销毁池。** 销毁分配器前，宿主停止新分配并收回所有对象。确认各 TE 的登记、映射视图和设备访问均已结束，再由原分配器[释放大块](../allocator/BufferAllocator详细设计.md#登记与回收)。

**原生执行器适配。** 将 `HixlTransferExecutor::RegisterRegion` 的按设备注册逻辑从 `AllocateHostArena` 中分离。`RegisterBuffer` 接收已存在的大块，在本实例的引擎上建立登记。沿用 `regions_` 的区间索引时，登记记录的 `ownsBacking` 固定为 `false`。回滚、注销和退出只解除本实例创建的注册，均不得调用 `free_memory` 释放传入的大块。

#### HccsFabricMem 的分块与引擎绑定

DataSystem 在相同配置下保持原有内存布局、引擎数量、绑定关系和选路结果。Worker 适配层读取现有配置，将容量和有序设备列表交给 `BufferAllocator`，将相同顺序的设备列表及传输选项交给 HIXL Transport。TE 公共接口不增加设备绑定参数。

| 配置 | Worker 的默认值与处理 |
| --- | --- |
| `ascend_transfer_type`、`ascend_device_ids` | 分别默认为 `ROCE` 和空列表。选择 `HccsFabricMem` 时要求非空、无重复且可见的逻辑设备列表，保留输入顺序 |
| `shared_memory_size_mb` | 生产构建默认 1024 MiB，`WITH_TESTS` 构建默认 64 MiB。设设备数为 `N`，容量必须是 `N × 1024` MiB 的正整数倍，检查失败直接报错 |
| `ascend_fabric_mem_register_owner_only` | 默认 `true`，每块只注册到原分配设备的引擎。显式设为 `false` 时，每块注册到全部配置的引擎 |
| `hixl_fabric_mem_enable_aicpu_unfold`、`hixl_cs_enable` | 分别默认为 `true`、`false`。SDK 沿用 Worker 发布的有效值 |

默认容量同样要通过校验。例如生产构建配置两个逻辑设备时，须显式提供至少 2048 MiB 且满足整除要求的容量。适配层不得自行扩容。

**内存与引擎。** Worker 启动时，HIXL Transport 先按配置为每个设备创建一个引擎。随后[分配器按设备等分容量](../allocator/BufferAllocator详细设计.md#按设备创建独立大块)，每个设备分配一块主机内存。TE 从一份 `MemoryDesc` 建立 `N` 条大块登记，将 `MemoryDesc::Block::deviceId` 记录的原分配逻辑设备直接传入 `BufferDesc::device`。HIXL 核验该设备在本实例可用，并确认来源和注册条件。普通 DRAM 附带设备号不足以证明分配来源。外部地址缺少可靠归属时，不得推测设备或自动切换全量模式。两种模式均保留原来的 `N` 块内存和 `N` 个 Worker 引擎。

| Worker 配置示例 | FabricMemory | Worker 引擎数 | 每块绑定的引擎 | 原生注册总次数 |
| --- | --- | ---: | --- | ---: |
| 16 个设备、256 GiB，使用默认值 | 16 块，每块 16 GiB | 16 | 原分配设备的 1 个引擎 | 16 |
| 相同设备和容量，显式设为 `false` | 16 块，每块 16 GiB | 16 | 全部 16 个引擎 | 256 |

**SDK 引擎。** DataSystem 保留同进程兼容客户端复用同一个单设备引擎的行为。设备、模式、地址、缓冲池、AICPU、CS 和线程配置须兼容。复用检查失败时返回错误，不能额外创建引擎规避冲突。Worker 和 SDK 分别管理自己的传输实例。客户端的 FabricMem 路径无需增加 HBM 原生注册，TE 仍按统一接口核验本地 HBM 范围。

**选取服务引擎。** `OpenSegment` 缓存授权范围及其 HIXL 服务地址、绑定关系和登记代次。HIXL 通过 `BufferDesc::Attributes` 取得这些信息，按 `GetLocalEndpoint` 的规则为读写选择服务引擎。业务只提交对象地址和长度，首次选中该路径后才建链。

- **仅向原设备注册。** 使用目标大块的分配设备。例如设备 3 分配的块由绑定设备 7 的线程登记，仍使用设备 3 的引擎。地址、NUMA 节点和线程绑定设备都不能单独证明分配归属。对外部映射，若 HIXL 只是可选能力且无法确定归属，该路径返回 `K_NOT_SUPPORTED`。Worker 的 `HccsFabricMem` 必需绑定缺少可靠归属时，按登记失败处理并整批回滚。两种情况均禁止自动扩大注册范围。
- **向全部引擎注册。** 设 Worker 配置的有序逻辑设备列表为 `devices`，SDK 当前设备的物理编号为 `p`。使用 `devices[N - 1 - (p % N)]` 对应的引擎。保留配置中的原始顺序，不能按设备编号排序或按目标大块的分配设备改选。

**合批。** 保留按目标引擎分组的行为。例如 Worker 的 `devices = [3, 11]`，SDK 物理设备编号为 0，三项读取依次命中设备 3、11、3 分配的块。默认配置下，第 1、3 项由引擎 3 服务，第 2 项由引擎 11 服务。全量注册时，三项均由引擎 11 服务。满足合批条件时分别形成两组和一组。后端按批次和原下标保存各项终态，TE 按原请求顺序返回。

**失败处理。** Worker 选择 `HccsFabricMem` 时按现有模式启动 HIXL，要求全部配置的引擎就绪。HIXL Transport 仅在该块规定的绑定全部成功后返回就绪。缺少规定绑定属于该模式的登记失败，必须向 TE 报错。任一引擎初始化失败或任一必需绑定注册失败，Worker 均不得报告就绪。按原范围回滚本次新增资源，不能减少引擎数、跳过失败绑定或改用其他模式。无法安全撤销的资源保留引用并隔离。

#### UC2　按服务引擎合批与执行

插件在确认逐项受理后，按目标引擎及任务兼容条件组织原生请求。每组保留原始请求下标，设备执行与用户等待共用同一组结果。

##### 构造任务与管理连接

[共用地址换算示例](Transport详细设计.md#ub-与-hixl-共用的地址换算)中，发起端 B 为 64 KiB 读取构造一项 `HixlTransferTask`。

| 字段 | 值及来源 |
| --- | --- |
| `op` | `HixlOp::Read`。反向传输使用 `HixlOp::Write` |
| 对端引擎 | 依据 A 经认证的后端属性和本地设备，按[绑定规则](#hccsfabricmem-的分块与引擎绑定)确定目标服务引擎 |
| `segments` | 一条 `DsHixlTransferDesc{0x20001000, 0x10028000, 65536}`。读写都按本地、远端、长度的顺序填入 |
| `deadline` | `GetDeadline(batchId, id)` 给出本地单调时钟截止点。不限时单独处理。若原生接口接受时长，按其单位和整数宽度转换剩余时间，派发前复核 |
| `registrationEpoch` | A 发布这段内存所需的物理登记代次。另行校验对端实例及本地登记状态，重启后不能只比较数字大小 |

假设连接已同步到代次 7，新增的物理登记要求代次 8。`CheckAndConnect` 发现旧连接未覆盖新增登记，`RefreshConnection` 等待旧传输退出后刷新连接。执行时持有共享访问权直至对应访问结束。若只在已开放的范围内交付另一个 KV 块的位置，段权限不变，原有描述和物理登记仍可复用。支持元数据重同步的实现也可在后端内完成相同检查。

##### 异步提交与任务推进

1. **受理。** 插件准备足够的任务和结果容量。名额不足时直接拒绝尚未接管的项并返回 `K_TRY_AGAIN`。同批其他已接管的项继续推进。调用线程不等待 `available_`、建链或传输。
2. **合批。** 保持设备顺序、内存块与引擎绑定以及已有调度策略。在同一本地与对端引擎、方向、内存传输类型和链路能力下，进一步确认时限与隔离条件兼容。若合批让一项到期时无法保护其他成员，投递前拆组。
3. **原生异步执行。** 支持异步直达的路径优先使用 `Hixl::TransferAsync`。插件在正确的 ACL 上下文完成连接准备并提交一组描述，保存 `TransferReq` 与成员下标的关联。仅有同步原语的路径可以在插件内部的有界工作线程执行，仍须满足相同的时限与访问结束条件。
4. **查询与结果保存。** 同一原生句柄只由一个执行者推进，允许多次观察到 `WAITING`。原生接口在 `COMPLETED` 或 `FAILED` 后可能释放句柄。插件同时核对厂商返回码和状态，取得终态后停止查询该句柄，确认访问安全后把组结果保存到各成员。TE 并发读取成员快照无需切换设备上下文，也不重复查询原生终态。
5. **原生能力差异。** 以 CANN 9.1 的[单句柄查询](https://www.hiascend.com/document/detail/en/CANNCommunityEdition/910/commlib/hixlug/llmcrv2_42_37.html)为例，终态不能重复查询，超时由调用侧判断。[批量查询](https://www.hiascend.com/document/detail/en/CANNCommunityEdition/910/commlib/hixlug/llmcrv2_42_38.html)仅在目标版本、设备和资源配置支持时由插件内部使用。超时后的连接清理必须核对共享范围与访问结束证据，不能为了单项取消中断其他成员。

#### UC3　乱序完成与独立交付

图中采用默认绑定，原下标 0 和 2 共用一条原生请求。下标 1 在另一引擎上独立推进，图中省略该组的重复调用。[逐项等待结果](#hixl-故障隔离与逐项结果)列出引擎 11 故障时宿主仍可使用的缓冲。

```mermaid
sequenceDiagram
    participant E as TransferExecutor
    participant H as HixlTransport
    participant B as HixlBatch
    participant X as HixlTransferExecutor
    participant D as HIXL
    E->>H: 对每个下标执行 Query(B, id)
    E->>H: AllocateBatch(B, 3)
    E->>H: Submit(B, [0, 1, 2], accepted)
    H->>B: 按原下标预留记录
    H-->>E: 逐项受理
    H->>X: 推进 HixlGroup [0, 2] 的 HixlTransferTask
    X->>X: CheckAndConnect，必要时 RefreshConnection
    X->>D: TransferAsync
    D-->>X: TransferReq
    loop 原生状态为 WAITING
        X->>D: GetTransferStatus(req, status)
        D-->>X: 原生返回码和状态
    end
    X-->>H: HixlTransferResult
    alt 已确认访问安全
        H->>B: 保存 results[0] 和 results[2]
        E->>H: GetTransferStatus(B, 2, out)
        H-->>E: 下标 2 的终态
        E->>H: GetTransferStatus(B, 0, out)
        H-->>E: 下标 0 的终态
    else 未能确认访问结束
        H->>H: 隔离相关设备资源，保留访问引用并继续确认
    end
    opt 所有已接管项完成交接且无并发访问
        E->>H: FreeBatch(B)
    end
```

#### 退出与重建

`Drain()` 关闭受理入口，继续推进已接管任务。单项 `Cancel` 只影响目标项，不断开共享连接。收齐可安全交付的终态、释放批次并解除登记后，`Finalize()` 阻塞等待本实例工作线程退出，最后释放连接和引擎引用。尚无法确认的 DMA 按[隔离规则](#hixl-故障隔离与逐项结果)处理。重建顺序见[大块登记与访问](#大块登记与访问)。

```mermaid
sequenceDiagram
    participant T as TransferEngine
    participant E as TransferExecutor
    participant S as SegmentManager
    participant H as HixlTransport
    participant X as HixlTransferExecutor
    T->>H: Drain()
    H->>X: 停止接纳，继续推进已接管组
    loop 受影响项未完成交接
        E->>H: GetTransferStatus
        H-->>E: 交付独立安全项，未确认访问结束的项仍在途
    end
    E->>H: FreeBatch
    S->>H: UnregisterBuffer
    H->>X: 通过 Region.handles 对应的原引擎注销
    alt 确认全部注销成功
        T->>H: Finalize()
        H->>X: Shutdown，等待线程退出后释放引擎引用
    else 无法确认已解除登记
        H-->>S: 保留引用，报告忙或原始错误
    end
```

### 4.4 模块依赖图

```mermaid
flowchart TD
    P["Plugin"] -->|"装载"| H["HixlTransport"]
    S["SegmentManager"] -->|"登记及属性"| H
    E["TransferExecutor"] -->|"请求与完成"| H
    H --> X["HixlTransferExecutor"]
    X --> D["HIXL 引擎"]
    X --> A["ACL 上下文"]
```

`BufferAllocator` 通过宿主和 TE 交付大块描述。HIXL 插件无需查询分配器，也不依赖 DataSystem 的对象管理模块。

### 4.5 关键数据结构

列出插件内部 **2 个类、7 个结构体、2 个枚举**。沿用的类型及适配后的批次记录均为私有实现示意。`Transport`、`BatchID`、`RequestID`、`Completion`、`BufferDesc` 与原生库类型由外部定义，不计入本模块。

| 类型 | 关键成员与定义 | 作用域及约束 |
| --- | --- | --- |
| `class HixlTransport` | 执行器引用、通过 `BatchID` 关联的 `HixlBatch` 私有槽 | 每个插件实例独立管理受理、交付和排空 |
| `class HixlTransferExecutor` | `options_`、`regions_`、`connections_`、`quarantined_` | 负责原生引擎、绑定、连接、投递和访问确认 |
| `struct HixlOptions` | `mode`、`client`、`devices`、`localIp`、`bufferPool`、`csEnable`、`aicpuUnfold`、`commPort`、`threads`、`registerOwnerOnly` | 启动前由适配层提供有效值，设备列表保持原顺序 |
| `struct HixlTransferExecutor::Region` | 以基址索引，含 `bytes`、`references`、`ownsBacking`、`allocationDevice`、`handles` | 每个句柄附注册设备编号，注销按原引擎执行 |
| `struct HixlTransferExecutor::Connection` | `mutex`、`connected`、`needsReconnect`、`registrationEpoch`、`localEpoch` | 记录某服务地址对应连接已同步的登记代次 |
| `struct HixlTransferTask` | `op`、`endpoint`、`segments`、`deadline`、`registrationEpoch` | 一次原生执行的输入。`endpoint` 保存已选服务引擎标识 |
| `struct HixlTransferResult` | `Status status`、`bool safeToRelease` | 一次原生任务结果，交付前检查安全性 |
| `struct HixlBatch` | 按原下标保存 `results` 和成员所属组 | 仅为本插件接管的项保存结果，允许稀疏下标 |
| `struct HixlGroup` | `members`、`HixlTransferTask task`、原生异步句柄 `nativeRequest` | 逐项保留范围、截止点和引用，原生终态只消费一次 |
| `enum class HixlMode` | `FabricMem`、`BufferPool`、`RoceDirect` | 原生模式。具体可用性取决于运行时与配置 |
| `enum class HixlOp` | `Read`、`Write` | 对应 `Request::OpCode` 的两个方向，地址顺序不变 |

**字段与传递边界。** `HixlOptions`、`Region`、`Connection`、`HixlTransferTask` 和 `HixlTransferResult` 的原生字段定义见 `src/datasystem/common/transfer/hixl/hixl_transfer_executor.h`。下表列出适配时必须一致的字段。仅获准的引擎标识、绑定和登记代次可以通过后端属性交付，原生指针、锁和句柄留在本进程。

| 记录 | 字段及类型 | 约束 |
| --- | --- | --- |
| `HixlOptions` | `std::vector<int32_t> devices`、`bool registerOwnerOnly` | Worker 传入显式解析后的有效值。默认绑定策略以 4.3 的配置表为准 |
| `Region` | `size_t bytes`、`size_t references`、`int32_t allocationDevice`、`std::vector<std::pair<int32_t, DsHixlMemHandle>> handles` | 字节数取完整大块长度。每个必需绑定有一对设备与句柄。引用归零且访问排空后才能注销 |
| `Connection` | `uint64_t registrationEpoch`、`uint64_t localEpoch`、`std::shared_timed_mutex mutex` | 在同一监听实例内比较代次。共享访问允许并发执行，独占访问时才允许刷新 |
| `HixlTransferTask` | `HixlOp op`、`std::string endpoint`、`std::vector<DsHixlTransferDesc> segments`、`HixlDeadline deadline`、`uint64_t registrationEpoch` | 字节地址与长度按完整范围核验。`deadline` 为本地单调时钟截止点 |
| `HixlBatch` | `RequestID → std::optional<Completion>` 的结果表和组关联 | 只为受理项保留记录，空结果表示尚无可交付终态 |
| `HixlGroup` | `std::vector<RequestID> members`、`HixlTransferTask task`、`TransferReq nativeRequest` | 每个成员都保留原下标。仅在原生异步提交成功后持有有效句柄 |

#### 状态与并发

`Query` 只通过 `GetRequest` 读取两端描述，无需私有批次。首次选中本实例时，`AllocateBatch` 通过 `SetBatchData` 安装 `HixlBatch`。`Submit` 用 `GetRequest`、`GetDeadline` 复制执行所需的信息，通过 `GetBatchData<HixlBatch>` 访问本实例的批次槽。禁止反向强持有 `BatchID` 或长期借用调用方容器。

多个提交线程可同时查询和提交。受理前须确保成员记录、执行名额和结果空间已保留。连接刷新与该连接的访问互斥，禁止持有全局批次锁等待设备。每条原生句柄只有一个推进者。确认访问安全后先写结果再发布终态，并发 `GetTransferStatus` 读取同一份快照。首次交付归还对应名额，重复读取不重复记账。`FreeBatch` 后释放剩余批次记录。

#### 持久化与恢复

原生句柄、登记和连接仅驻留进程。相同地址上的新实例必须重建登记。服务端变更登记后，发起端按段刷新规则取新授权，随后由插件检查物理登记代次，按需刷新原生连接。

### 4.6 组件接口设计

以下为 `HixlTransferExecutor` 的私有适配签名。`RegisterRegion` 仅接收已分配的大块，所有权由分配方保留。`Connection` 的共享访问权由取得它的工作线程在确认访问结束后释放。

```cpp
/**
 * @brief Initialize a service engine on the selected logical device.
 * @param[in] device Logical device ID from the ordered device list.
 * @return Success once the engine is ready, or the native setup error.
 */
Status InitEngine(int32_t device);

/**
 * @brief Register an existing mapping with the required HIXL engines.
 * @param[in] address Base of an existing mapping.
 * @param[in] size Mapping length in bytes.
 * @param[in] allocationDevice Verified logical device of the allocation.
 * @return Success after all required bindings, or the registration error.
 */
Status RegisterRegion(uintptr_t address, size_t size, int32_t allocationDevice);

/**
 * @brief Acquire a lease on a connection suitable for this task.
 * @param[in] task Native operation with deadline and registration epoch.
 * @param[in,out] connection Link state for the selected service engine.
 * @param[out] lease Shared access held until the operation is safe to release.
 * @return Success with a usable link, or the connection or timeout error.
 */
Status CheckAndConnect(const HixlTransferTask &task, Connection &connection,
                       std::shared_lock<std::shared_timed_mutex> &lease);

/**
 * @brief Refresh remote registration state while holding exclusive access to the connection.
 * @param[in] task Operation requiring the refreshed registration.
 * @param[in,out] connection Link to refresh exclusively.
 * @return Success after synchronization, or the original refresh error.
 */
Status RefreshConnection(const HixlTransferTask &task, Connection &connection);
```

`Start` 通过执行器调用 `InitEngine`。`RegisterBuffer` 按块调用 `RegisterRegion`。`Submit` 接管后由后台线程调用 `CheckAndConnect`。后者若需刷新，先退出现有共享访问，再由 `RefreshConnection` 取得独占访问权并复查代次。投递前重新取得共享访问权，核验剩余时限。

## 5. 对外接口

### 5.1 调用接口

应用使用 [TE 用户接口](详细设计.md)。例中 `te` 已登记本地目标 HBM，`segment` 已打开，远端提供方已授权读取相应主机内存。调用方先判断 `callStatus`，再判断 `tasks[0].error`，成功后才能消费目标数据。

```cpp
/**
 * @brief Read a 64 KiB remote block into registered HBM.
 * @param[in] te Initialized engine with the destination registered.
 * @param[in] segment Open segment of the remote provider.
 * @param[in] address Authorized remote virtual address.
 * @param[out] dst Registered HBM destination of at least 64 KiB.
 * @return Call status and the ordered transfer result.
 */
TransferResult ReadBlock(TransferEngine &te, SegmentID segment, uint64_t address, void *dst)
{
    Request req{Request::OpCode::READ, dst, segment, address, 64 * 1024};
    return te.TransferSync({req});
}
```

开发者实现 [Transport 接口](Transport详细设计.md)。下表列出本后端对每个入口的处理。

#### 接口映射

| 调用方与时机 | 接口与参数 | 本后端的处理 |
| --- | --- | --- |
| TE 每实例启动一次 | `Start()` | 复用 `HixlTransport::Init`、`HixlTransferExecutor::InitEngine`。准备设备上下文、引擎、工作队列和完成队列，按配置确认 FabricMem、BufferPool 或 RoceDirect 模式。接入已有内存时仅检查传输和登记所需的原生能力，分配和释放函数由分配方检查 |
| 段管理按本地登记范围调用 | `RegisterBuffer(buffer, mode, attrs)` | 复用 `RegisterMemory`、`RegisterRegion`、`Covers`、引擎标识查询。按角色和模式建立本实例的注册。按授权发布引擎标识和登记代次。禁止为每个 KV 子区间重复注册大块内存 |
| 执行器按候选、按项查询 | `Query(batchId, id) const` | 复用 `HixlOptions`、本实例的登记记录、对端描述。检查本地设备、内存来源、执行角色、模式、方向和完整范围。声明直达的路径若无法保证直达，返回 `K_NOT_SUPPORTED` |
| 执行器每批首次选中本实例时一次 | `AllocateBatch(batchId, requestCount)` | 创建 `HixlBatch` 并安装到私有槽。受理后再关联原下标、组成员及原生句柄，后续追加共用 |
| 执行器按组选定原下标，可追加 | `Submit(batchId, ids, accepted)` | 复用现有引擎选择逻辑、`CheckAndConnect`、原生 `TransferAsync`。先决定逐项受理，在正确的设备上下文按兼容组异步提交，不等待名额或连接 |
| 执行器按已受理项并发查询 | `GetTransferStatus(batchId, id, out)` | 复用 HIXL 原生状态查询、故障隔离和内部访问确认。插件按原生请求统一推进，TE 按原下标读取成员结果。原生终态只消费一次 |
| 执行器请求取消单项 | `Cancel(batchId, id)` | 仅请求停止指定项，不断开共享连接。不支持独立停止时返回 `K_NOT_SUPPORTED` |
| TE 退出，停止派发后 | `Drain()` | 发起排空并保留完成通道，继续查询既有原生请求 |
| 执行器在该批最后一次后端调用退出后 | `FreeBatch(batchId) noexcept` | 交接全部已接管项后释放组关联和稳定结果，不能再次消费原生终态 |
| 段管理撤销原登记时 | `UnregisterBuffer(buffer)` | 复用 `UnregisterMemory`、`IsQuarantined`。通过原引擎注销。尚有不确定访问时隔离相关资源并报告故障 |
| TE 后台线程完成批次和登记清理后一次 | `Finalize()` | 复用 `Shutdown`。等待本实例的工作线程退出，再释放引擎引用 |

除 `FreeBatch` 返回 `void` 外，各接口均返回 `Status`。`attrs` 为可选输出，`mode` 为提供方授予对端的访问上限。`requestCount` 是原批大小，`accepted[j]` 对应 `ids[j]`。`Submit` 调用失败时本次未接管任何项且输出为空。调用成功时逐项检查 `accepted`。队列满的项返回 `K_TRY_AGAIN`，不重提、不换路。

每次成功的 `AllocateBatch` 对应一次非阻塞的 `FreeBatch`，即使后续所有项均被拒绝也须配对。建批失败由插件回滚，本次不调用 `Submit` 和 `FreeBatch`。

`GetTransferStatus` 成功且 `out` 为空表示仍在途。查询失败不能据此释放引用。`Drain` 非阻塞地启动排空。正常运行时可独立回收批次或注销登记，无需先退出实例。注销尚未完成时返回 `K_NOT_READY` 并保留登记。并发调用、超时和回收规则见 [Transport 接口契约](Transport详细设计.md#54-transport-接口契约)。

### 5.2 部署与初始化参数

自动发现检查 `/dev/davinci[0-9]*`。显式选择 HIXL 时，插件将协议选项交由 HIXL 核验，初始化失败直接报告原始原因。示例仅指定协议，Worker 的设备列表、容量和模式沿用 [HccsFabricMem 参数表](#hccsfabricmem-的分块与引擎绑定)。

```cpp
config.transports = {
    {"hixl", R"({"comm_resource_config.protocol_desc":["hccs:device","roce:device"]})"}
};
```

### 5.3 环境变量

插件不新增 TE 专用环境变量。设备可见性和运行库路径由部署环境提供，逻辑设备编号按该进程实际可见的设备解释。

## 6. 约束与风险

### 6.1 约束

声明读取能力的路径须单独验证写能力。若无法覆盖完整范围、方向、直达条件或有限时限要求，在接管前返回 `K_NOT_SUPPORTED`。名额不足返回 `K_TRY_AGAIN`。已接管但派发前到期的项交付 `K_TRANSFER_TIMEOUT`、`UNCHANGED`、0 字节。已派发的项须确认访问结束。`Wait` 超时不会取消请求，宿主继续保留依赖资源。

### 6.2 性能与资源上限

| 路径 | 成本及控制手段 | 验证依据 |
| --- | --- | --- |
| 启动与登记 | `N` 个设备各一个服务引擎，按原设备登记 `N` 次，全量登记 `N²` 次。池内对象复用大块登记 | 原生引擎数、注册次数、启动时间 |
| 首次命中和刷新 | 建链、旧连接排空及登记同步可能增加尾时延。已有连接覆盖目标代次时复用 | 分开记录首次访问、已有连接与新增登记后的首次访问 |
| 稳态关键路径 | 地址核验、选取服务引擎、分组、提交和完成查询均影响端到端时延。同组复用原生句柄和设备上下文 | 每批成员数、组数、原生调用次数、各引擎负载、端到端分位数 |
| 异常与积压 | 已受理未交付项持有名额和引用，受执行及结果容量的共同限制。隔离任务仍占资源 | 已接管未交付数、拒绝次数、隔离时长、在途引用 |

### 6.3 风险与诊断

#### HIXL 故障隔离与逐项结果

HIXL 保留现有的故障隔离范围。每个原生任务关联其覆盖的原始下标、访问区间和执行结果。`safeToRelease` 仅供适配器内部判断。`GetTransferStatus` 可先返回已证明安全的独立项，无需等待其他原生任务完成。

| 原生执行情况 | 处理与交付 |
| --- | --- |
| 任务成功，完整数据已可见，相关访问已结束 | 为该任务覆盖的每个操作分别交付一次 `K_OK`，完成字节数取该项长度 |
| 已接管但确认在原生派发前失败 | 按实际原因交付失败，目的范围为 `UNCHANGED`。仅符合[建链失败条件](TransferExecutor详细设计.md#建链失败后的自动回退)时允许 TE 重新选路 |
| 执行失败，访问已经结束，无法确定哪些字节被改写 | 对受影响的项保留原始错误，按 `UNKNOWN` 报告写入影响，禁止重放 |
| `safeToRelease == false` 或无法确认 DMA 已停止 | 隔离受影响的资源并上报，继续持有登记及在途引用，暂不交付受影响项。确认停止或已可靠隔离后按[完成契约](Transport详细设计.md#gettransferstatus-读取终态)各交付一次终态 |

**隔离范围。** 仅一条连接失效时，沿用该连接的重连逻辑。原生执行器已隔离时停止向它提交新任务。若原生任务只能给出整体结果，或多项共用的访问范围无法分开确认，保留所有受影响的项。隔离标记本身不能证明设备已经停止访问。各模式须分别验证排空或可靠隔离的条件，并遵守[有限时限的受理要求](Transport详细设计.md#submit-逐项接管)。

**三项读取示例。** 采用上例的默认绑定，三项使用互不重叠的接收区。引擎 3 对应的任务已成功，数据可见且两端访问结束。引擎 11 对应的任务报错，仍无法确认设备是否会继续访问。TE 收到前一组完成记录后，立即查询得到以下结果。

| 查询 | 返回值 | 原因 |
| --- | --- | --- |
| `Wait(batchId, requestIds[0], 0)` | `K_OK` | 引擎 3 的第一项已完成 |
| `Wait(batchId, requestIds[1], 0)` | `K_PENDING` | 引擎 11 的访问尚未确认结束 |
| `Wait(batchId, requestIds[2], 0)` | `K_OK` | 引擎 3 的另一项已完成 |
| `Wait(batchId, 0)` | `K_PENDING` | 整批仍有一项在途 |

下标 1 的请求确认访问结束后，TE 按该项的错误和时限交付终态。下标 0、2 的成功结果保持不变。若三项共用一份业务引用，宿主仍须等所有依赖者使用结束后再归还该引用。

#### 诊断顺序

1. Worker 无法就绪时核对有效配置、设备顺序、大块分配设备和已成功绑定集合，区分引擎启动失败与登记失败。
2. 首次访问或重建后失败时核对服务实例、登记代次、连接刷新结果及剩余时限。只记录必要标识，禁止输出原生访问凭据和数据内容。
3. `Wait` 长期未完成时，从批次原下标查到任务组和服务引擎，核对原生状态、访问结束依据及隔离范围。对照 `hixl_rh2d_read_request_total` 与 `hixl_rh2d_read_latency`，按原生读取调用计数和统计微秒时延。合批成员数和重复查询次数不计作原生读取次数。

## 7. 落地步骤

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P1 插件接入 | HixlTransport | 接通插件加载、配置核验、角色和设备选择 | 加载器、CANN 与 HIXL | UT1 通过，目标配置下引擎数与 SDK 复用符合约定 |
| P1 登记与连接 | HixlTransferExecutor | 分离外部内存登记与原生分配，完成逐块绑定、回滚和注销 | 引擎初始化、外部大块描述 | UT2、IT1 通过，保留对象重建后可读 |
| P1 异步执行 | HixlTransport | 接入原生异步提交、逐项完成和隔离 | 已登记引擎与原生异步接口 | UT3、UT4、IT2、IT3 通过，满足时限与访问保证后开放对应路径 |
| P1 联调 | 同版本 SDK 与 Worker | 对照现有配置下的引擎选择与合批 | 通过异常验证的设备插件 | 按 8.3 验证端到端时延。切换或回退前排空旧实例，禁止混用旧登记 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `hixl_options_test.cpp` | UT1 绑定和容量 | 参数化设备数、重复编号、乱序列表和容量 | 校验失败不调整容量或改选设备 | 默认与显式配置、非法设备与容量 |
| `hixl_transfer_executor_test.cpp` | UT2 引擎和连接 | 模拟同实例代次 7 到 8、相同地址的实例重启 | 核验刷新期间无旧访问被提前断开 | 换代、同址重启和旧连接退出 |
| `hixl_transport_test.cpp` | UT3 受理与查询 | 模拟名额不足、终态仅能消费一次、反向并发读取、重复读取和单项取消 | 核对每项只交接一次 | 按组接管、按项交接与并发读取 |
| `hixl_transport_test.cpp` | UT4 退出与故障 | 注入绑定中途失败、回滚失败和 DMA 未停止 | 验证保留危险范围引用，无分配器内存释放调用 | 初始化回滚及未确认安全的隔离路径 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 2 | 按现有设备列表与容量初始化，登记后重建 | 分别验证默认、显式按设备及全量绑定，注入部分失败 | 大块、引擎与绑定次数对齐现有实现，失败可回滚或隔离 |
| IT2 | UC2，目标 1、4 | 多引擎按兼容性合批 | 交错组间完成，重复查询原下标 | 每个原生终态只消费一次，成员结果按原下标分别可查 |
| IT3 | UC3，目标 4 | 不同引擎并发执行 | 一组异常，延迟访问结束确认 | 未确认访问保留引用，其他组独立完成 |

#### IT1　UC1 大块登记、回滚和重建

| 用例 | 必须观察到的结果 |
| --- | --- |
| 相同配置分别运行现有 Worker 与接入 TE 的 Worker，16 个设备、256 GiB，依次省略绑定选项、显式传 `true`、显式传 `false` | 三次均为 16 块、16 个引擎。逐块核对分配设备、容量、绑定集合，原生注册次数依次为 16、16、256。反复分配和归还对象不增加次数 |
| Worker 设备列表为 `[11, 3]`，SDK 物理设备编号为 0、1、2，显式全量注册 | 三次读写分别选中设备 3、11、3 的引擎。与现有实现逐项比较引擎及分组，覆盖非连续设备编号和取模回绕 |
| 同进程两个兼容 SDK 客户端，再加入不同设备的客户端 | 前两者复用一个客户端引擎。第三者复用失败并报错，不增加引擎 |
| 全量注册中某个引擎注册失败 | 已注册的句柄逐一回滚，整批不发布，Worker 未就绪，不切换为仅向原设备注册 |
| Worker 先启用 HIXL FabricMem，再创建 16 块 FabricMemory。按原设备登记，注入注销忙，重试成功后保留对象并重建 TE | 两个实例各完成 16 次原生注册。旧实例注销 16 次，未释放大块。新实例使用新句柄和新发布的描述，原地址上的数据可读 |
| `HccsFabricMem` 模式下 HIXL 登记中途失败 | 回滚本批新增登记，未释放分配器持有的大块。无法确认注销成功时保留相应引用并隔离 |
| HIXL 在设备 3 分配，设备 7 的线程发起登记 | 限制使用原分配设备时，仅在设备 3 对应的引擎上登记。切换工作线程后仍使用该引擎，注销不释放原分配 |
| 独立 HIXL 提供方从空表接入外部映射 | 单设备首次注册一次，注销后应用仍持有内存。无法取得物理句柄时不发布该路径。限制使用原分配设备但归属未知时，不向其他设备试注册 |
| HIXL 共用登记、新增登记、对端重启 | 授权子区间可复用原有登记。新增物理登记按需刷新。新实例不复用旧连接 |

#### IT2　UC2 合批与设备访问

| 用例 | 必须观察到的结果 |
| --- | --- |
| 非零授权起点、两端偏移不同，读写各一次 | UB 与 HIXL 得到相同的本地和远端地址，只有方向变化。越界、整数溢出和权限错误均不触发原生提交 |
| 两项共用一个 HIXL 原生异步句柄，原生终态只能消费一次 | 在正确设备上下文查询。按相反顺序并发读取两个成员，验证原生终态只消费一次，结果稳定，单项取消不破坏其他成员 |
| 直达路径在受理后发生设备状态变化 | 原生投递前复核，不以隐式中转改变直达承诺。已接管项按实际结果完成，只有满足建链失败回退条件时才换路 |

#### IT3　UC3 故障隔离与完成

| 用例 | 必须观察到的结果 |
| --- | --- |
| HIXL 三项分别命中引擎 3、11、3，目标区间独立。引擎 3 完成，引擎 11 的 DMA 状态不明 | 单项查询依次返回 `K_OK`、`K_PENDING`、`K_OK`，整批为 `K_PENDING`。无重复投递或提前归还。确认旧访问结束后，仅补交尚未完成项的终态 |
| 同一 HIXL 原生任务失败，无法区分各项访问范围，原生执行器被隔离 | 拒绝该执行器的新提交，保留全部受影响项及登记。不得仅凭隔离标记交付终态。验证不影响已独立完成的其他任务 |
| HIXL 无可用名额、已入队后超时、结果不安全 | 分别验证未接管时直接报告 `K_TRY_AGAIN`、未派发失败、隔离并继续跟踪。无一情况提前解除 DMA 引用 |

### 8.3 性能与恢复验证

在相同设备与拓扑、容量、请求分布和并发度下对照现有实现，分别测量冷启动、连接复用、按原设备登记和全量登记。记录端到端平均时延、P99、P99.99、PMax，结合各引擎负载和合批前后原生调用数解释差异。重启服务端并注入旧连接迟到事件，验证同一 `peer` 保留 `SegmentID` 后按需刷新，旧连接及旧登记无法用于新任务。直达能力、设备可见性、故障隔离和性能须在目标设备与运行库版本上验证。
