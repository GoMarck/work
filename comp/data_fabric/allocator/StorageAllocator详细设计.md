# StorageAllocator 详细设计

| 属性 | 内容 |
| --- | --- |
| 创建 / 修改 | 2026-12-15 / 2026-12-31 |
| 阶段 | 节点内多盘与命名空间分配、TE 联调、重启恢复 |
| 前置 | [Allocator 概要设计](概要设计.md#21-设计目标与问题映射) · [TE 存储寻址](../transfer_engine/SegmentManager详细设计.md#段与文件成员) |

## 1. 需求背景与目标

KV Cache 和 Spill 可以共用一组 SSD。业务若自行选择文件、维护空闲位置，很难共享容量，也难以在重启后辨认哪些区间仍被占用。

Worker 只向 `StorageAllocator::Allocate` 指定所需字节数。分配器选择存储成员并预留区间，Worker 保存原始 `StorageAllocator::Allocation`。SDK 发起 `Set` 时，Worker 向 SDK 交付 `Location` 和获准写入的起点、长度。Worker 主动落盘时可直接使用自己持有的位置。两种场景都由 TransferEngine（TE）执行写入。**分配器决定数据在受管范围内的落点，TE 选择传输路径，DataSystem 决定副本何时发布和淘汰。**

[Allocator 概要设计](概要设计.md#43-分配器与-te-如何协作)说明分配器如何与 TE 协作。第 5 章的接口覆盖文件与块设备。受管文件和规划中的 OBS/S3 对象都需支持[独占与共享布局](#独占与共享布局)。外部存储的寻址和提交接口另行定义。

| 序号 | 继承的概要目标 | 本模块的验收条件 | 阶段 |
| --- | --- | --- | --- |
| 2 | 共享节点内的存储容量 | 同一实例从多盘或多个命名空间中选址，重复路径不增加可用容量 | 空间管理 |
| 3 | 交付指定范围，所有者保留原分配 | SDK 持获准位置读写，Worker 保存原始分配。换路径不改坐标 | TE 联调 |
| 4 | 旧访问结束后再复用 | 在途范围不归还，重启后恢复占用，恢复依据不足的范围继续隔离 | 回收与恢复 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 表示什么 | 创建与使用 |
| --- | --- | --- |
| `StorageDesc` | 已就绪实例的身份、受管条目和访问条件 | 工厂初始化时确定，由 `Describe()` 导出，宿主交给 TE |
| `StorageAllocator::Allocation` | 一次分配的完整结果，包含 `location`、`offset` 和 `length` | 宿主保留原记录，使用结束后向原实例归还 |
| `Location` | 指定存储成员，如某个文件或命名空间 | 同一成员上的多笔分配可共用该位置。传输范围由 `Request` 单独给出 |
| `SpaceInfo` | 当前实例的容量与连续空间快照 | 供调度参考，不预留容量 |

### 2.2 本模块职责

#### 单节点的分配范围

| `StorageAllocator::Type` | 一个实例管理什么 | 如何定位分配结果 |
| --- | --- | --- |
| `LOCAL_DISK` | 本节点一组缓存目录，可分布在多块 SSD 上 | 选中的根目录、具体文件实例和文件内的字节区间 |
| `NVME` | 一个或多个 NVMe 命名空间（Namespace）内的受管窗口 | 命名空间内的字节区间。通过 NVMe-oF 访问同一命名空间时沿用该位置 |

**缓存目录由一个 `StorageAllocator` 实例独占管理。** 只有该实例可以在目录中创建、命名、重命名、删除和恢复缓存文件。其他进程可以按授权打开已有文件并读写指定区间，不能自行创建、替换、截断或删除文件。独占范围限于配置的缓存目录，同一挂载盘上的其他目录可独立使用。

例如，一台 Worker 将 `/mnt/nvme0/cache` 和 `/mnt/nvme1/cache` 两个目录交给同一个 `LOCAL_DISK` 实例。业务每次只指定大小。分配器在两块盘之间分担负载，决定创建单对象文件还是从已有的容器文件中划出空间。文件数目、对象布局和选盘策略都不改变调用方式。

`NVME` 实现选择一个命名空间，在其受管窗口内分配连续区间。一个命名空间可以经多条路径访问，连接和队列由传输后端管理。**同一物理范围只能有一份有效的分配状态。** 多条路径、重复打开或在多个 TE 中登记均不能增加可用容量。不同实例独立管理的范围须互不重叠。

### 2.3 协作方职责

| 事项 | 归属 | 交接条件 |
| --- | --- | --- |
| 节点选择、索引与预留版本 | DataSystem | 选定实例后申请，保存并核对原分配 |
| 登记、授权范围内的选路和读写 | TE 和 Transport | 根据存储描述和本次位置访问，报告传输结果 |
| 发布、失联处置和淘汰 | 宿主 | 撤销旧授权、确认访问结束，凭原记录归还 |

## 3. 典型使用场景（UseCase）

### 3.1 KV Cache 与 Spill

```mermaid
flowchart LR
    W["Worker 处理 KV Cache 或 Spill"] -->|申请与归还| A["StorageAllocator"]
    A -->|返回 Allocation| W
    W -->|交付 Location 和获准范围| C["SDK"]
```

| 操作 | 宿主需要的结果 | 异常处理 |
| --- | --- | --- |
| 缓存一组 KV 页 | 每次申请返回一个连续区间，允许后续仅回读其中一页 | 申请失败保留已有副本，由宿主决定是否换位置 |
| 普通对象落盘 | 同一接口预留空间，写入结果和可靠性满足要求后才能淘汰内存副本 | 未知写入结果保留分配，不能直接发布 |
| 重启后重用存储 | 原编号、条目绑定和占用可以恢复 | 身份或占用冲突时隔离，禁止凭同名文件恢复授权 |

### 3.2 用例总表

| 用例 | 使用者 | 场景 | 需要什么 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker | 多盘预留 | 目标 2，共用容量 | [创建实例与登记](#创建实例与登记) | IT1 |
| UC2 | SDK 与 Worker | 文件或命名空间读写 | 目标 3，跨进程使用授权位置 | [位置换算](#从分配位置到传输位置) | IT2 |
| UC3 | Worker | 淘汰、失联、重启 | 目标 4，保持有效占用 | [重启与恢复](#重启与恢复) | IT3 |

## 4. 方案设计

### 4.1 类图

```mermaid
classDiagram
    class StorageAllocator {
        +Create(type, capacity, extraArgs, out) Status
        +Describe() StorageDesc
        +Allocate(size, out) Status
        +Free(allocation) void
        +GetSpaceInfo(info) Status
    }
    class StorageDesc
    TransferEngine ..> StorageDesc : 登记与注销
    StorageAllocator ..> StorageDesc : 导出
    class Allocation {
        +Location location
        +uint64_t offset
        +uint64_t length
    }
    StorageAllocator ..> Allocation : 分配与归还
    Allocation *-- Location : 定位成员
    StorageAllocator ..> SpaceInfo : 查询
```

`StorageDesc` 的有效期与单笔 `Allocation` 相互独立。动态创建新文件无需重新登记所在目录，销毁某个描述副本也不改变空间占用。

### 4.2 开发视图

公开接口见 [`storage_allocator.h`](../api/include/datasystem/storage_allocator.h)。分配器和 TE 共享 [`resource_desc.h`](../api/include/datasystem/resource_desc.h) 中的资源定义，命名空间为 `datasystem::v2`。

`allocator/` 与 `transfer_engine/`、`plugin/` 同级。StorageAllocator 的创建入口通过共用加载框架选择实现。文件和命名空间实现共享位置表示，各自维护介质约束。分配器与执行存储 I/O 的 Transport 分别加载。例如管理本地目录不要求加载 NVMe 专用传输库。以下为分配器内部的建议布局。

```text
yuanrong-datasystem/
├── include/datasystem/       storage_allocator.h、resource_desc.h
├── tests/ut/allocator/       多盘分配、并发回收、位置编码与重启恢复
└── allocator/
    ├── factory.h       内部工厂声明及初始化约定
    └── storage/        工厂、实例编号、条目映射与空间记录
        ├── local/      目录管理、文件编号和文件内区间
        └── nvme/       命名空间身份、受管窗口和块对齐
```

#### 按类型装配存储分配器

`StorageAllocator::Create` 按 `LOCAL_DISK` 或 `NVME` 选择实现，向[共用加载器](../plugin/详细设计.md#51-调用接口)取得 `StorageAllocatorFactory`。本地目录实现可在自己的实现文件中导出。

[`StorageAllocatorFactory`](../api/allocator/factory.h) 使用 `datasystem.storage_allocator/1`。`LOCAL_DISK` 映射为 `local_disk`，`NVME` 映射为 `nvme`。`ALL_CAPACITY` 原样交给存储实现解析。工厂调用 `Create(capacity, extraArgs, out)`，内部先无参构造具体类，再调用 `Status Initialize(uint64_t capacity, const std::string &extraArgs)`。初始化失败时析构临时实例并返回原始错误。该方法仅供[工厂适配](../plugin/详细设计.md#工厂签名与创建责任)使用，应用接口保持不变。

```cpp
DS_EXPORT_PLUGIN(StorageAllocatorFactory, "local_disk", LocalDiskAllocator);
```

加载器在首次加载前核验 SHA-256。工厂按 `capacity` 和 `extraArgs` 创建实例并完成管理范围检查、初始化或恢复。失败时不交付实例，已持久化且仍有效的记录按恢复契约保留。进程内复用工厂不会共享空间管理权。只有宿主显式执行 `RegisterStorage` 后，TE 才能按登记信息匹配传输路径。

### 4.3 关键交互

#### 创建实例与登记

```mermaid
sequenceDiagram
    participant W as Worker
    participant A as StorageAllocator
    participant T as Worker 侧 TE
    W->>A: Create 指定类型和受管范围
    A->>A: 核验管理权并创建或恢复绑定
    A-->>W: 实例就绪
    W->>A: Describe
    A-->>W: StorageDesc
    W->>T: RegisterStorage 登记描述
    T-->>W: 返回登记结果
    alt 登记成功
        W->>A: Allocate 预留对象空间
        A-->>W: 返回原始 Allocation
    else 登记失败
        W->>W: 不向读写方开放该实例
    end
```

**创建。** Worker 将类型、总容量和实现专属配置传给工厂，按[初始化参数](#52-部署与初始化参数)核验管理范围。新实例分配编号，恢复已有实例时沿用已核实的绑定。

**登记存储实例。** 存储提供方只使用 `StorageAllocator::Describe()` 的返回值登记存储。分配器在 `Create` 成功时已确定实例身份、管理范围和访问条件。`Describe()` 按值返回这些信息的只读快照 `StorageDesc`。Worker 通过 `auto desc = storage.Describe()` 取得描述，调用 `workerTe.RegisterStorage(desc)` 并检查返回的 `Status`。可选的第二个参数 `mode` 限定对端对整个实例的访问方向，默认 `Permission::RDWR`，也可指定 `Permission::RDONLY` 或 `Permission::WRONLY`。每个目录或命名空间窗口仍受自身访问条件约束。

- **导出。** `Describe()` 读取已有实例信息，不新建文件或设备连接。同一实例的受管范围和访问条件不变时，重复导出的描述等价。使用相同配置创建的其他实例不能替代原实例。
- **登记。** TE 持有描述的不可变副本，调用结束后无需保留调用方的 `desc` 或引用分配器。分配器保管空间元数据。TE 拒绝同一段中指向不同资源的冲突编号，不能自行重编号。TE 结合已装配的后端判断访问能力，后端在选中后准备原生句柄。
- **寿命。** 空间申请和归还独立于登记。TE 重建后可重新登记仍有效的实例。`workerTe.UnregisterStorage(desc)` 使用原描述或同一实例的等价描述解除登记，原分配仍由宿主持有。详见[段与文件成员](../transfer_engine/SegmentManager详细设计.md#段与文件成员)。

#### 预留与回收

`LOCAL_DISK` 分配区间时，可以复用分配记录中已有的容器文件，也可以创建新文件。新文件须以排他方式创建。若目标名称已存在，分配器拒绝创建，保留原文件内容，不将该文件纳入本次分配。分配成功后，执行方才能按登记的目录和命名规则打开该文件。

`NVME` 实例分配前已从管理面或可信配置取得容量、块大小和受管窗口。首次连接设备时由后端复核。

`Describe()` 返回登记所需的实例信息。`GetSpaceInfo(info)` 查询随申请和归还而变化的容量快照，内存分配器无需提供相同的统计字段。分配器在成功预留时同时更新有效分配记录和容量统计。并发申请不得交付重叠区间。失败时保持原有占用和出参不变。`freeBytes` 可以分散在不同盘或多个区间中。容量快照供调度参考，一次申请能否满足以 `Allocate` 的结果为准。

归还前，宿主按对象版本核对原始分配，撤销旧授权并确认所有使用都已结束。分配器校验所属实例和完整的在用区间，回收时一并处理对齐填充。`Free` 成功后清空传入的 `Allocation`，失败时保留原记录。若桶内同一偏移已重新分配，前后两次分配的坐标可能完全相同。宿主必须在调用 `Free` 前排除旧请求，不能仅凭位置和范围推断归还权。

`Wait` 超时不取消传输。等待超时、取消受理或连接断开都不能证明访问已经结束。`Wait(batchId, requestIds[i], 0)` 返回 `K_PENDING` 时须保留该项相关的缓冲和存储区间。单项终态只解除该项的占用。宿主还要确认其他请求、视图和业务引用已经退出。若 SDK 在直写中失联，Worker 继续持有原分配并隔离受影响的范围，直至确认旧写入不会再发生。

**区间归还与文件回收。** `Free` 归还一笔分配。容器中还有其他分配时，文件继续使用。最后一笔归还后，分配器按布局决定保留空文件或删除动态文件。承诺在登记期内持续可用的文件，即使为空也须保留至相关登记退出。各执行进程的 Transport 自行管理[文件与设备句柄](../transfer_engine/Transport详细设计.md#文件与设备句柄的复用)，动态文件不保留阻碍回收的空闲引用。分配器无需跟踪哪些 SDK 打开过文件，也无需逐次通知 TE 注销。

#### 同一分配的写入与淘汰（UC2、UC3）

```mermaid
sequenceDiagram
    participant S as SDK
    participant W as Worker
    participant A as StorageAllocator
    participant E as SDK 侧 TE
    S->>W: Create 申请对象空间
    W->>A: Allocate
    A-->>W: 原始 Allocation
    W-->>S: 预留标识、Location、写入起点与长度
    S->>E: WRITE 提交写入
    alt 全部字节写入成功且可见
        E-->>S: 单项完成
        S->>W: 请求发布
        W->>W: 核验版本与可靠性要求
        Note over W: 淘汰时撤权并确认全部使用结束
        W->>A: Free 原始 Allocation
        Note over A,W: 归还成功时清空传入的 Allocation
    else SDK 失联且旧写入未确认结束
        W->>W: 保持原分配并隔离范围
    end
```

Worker 可只允许 SDK 访问分配的一部分。SDK 收到存储成员和获准范围，Worker 保留完整的 `Allocation`。完整的[写入、回读与淘汰流程](#业务读写与发布)由宿主组织。分配器不根据传输结果自动执行归还。

#### 独占与共享布局

Worker 为每条 KV 单独申请空间，保存业务 Key、版本与原分配的映射。`StorageAllocator` 决定分配落到哪个文件或对象。以先写入 4 MiB 的 A，再写入 8 MiB 的 B 为例，下面两种布局都允许 B 独立归还。

| 布局 | 本地文件中的位置（同一 `locId`） | 受管 OBS/S3 对象中的位置（规划中） | 归还 B 的影响 |
| --- | --- | --- | --- |
| 一条 KV 独占一个文件或对象 | A 在文件 42，B 在文件 43，均从偏移 0 开始 | A、B 分别使用不同的对象键，各自整对象写入 | B 所在文件或对象可单独回收，A 不受影响 |
| 多条 KV 共用一个文件或对象 | A、B 共用文件 42，起始偏移分别为 0 和 4 MiB | A、B 使用同一个对象键，各自在对象内占用一段区间 | 只归还 B 的分配，保留 A 所在的文件或对象 |

**独占布局无需等待下一条 KV。** B 就绪后，Worker 可立即通过 TE 写入文件 43 的 8 MiB 区间。若 B 独占云对象，则单独提交该对象，写入成功且可见后由 Worker 核验发布条件。B 写入失败不影响 A。独占文件和共享文件的第一笔分配都可能从偏移 0 开始。分配器依据在用记录决定能否回收整个文件。

**共享文件上的两笔分配。** A 和 B 在同一目录的文件 42 内，`Location` 完全相同。A 的 `Allocation` 从 0 开始，长度 4 MiB。B 从 4 MiB 开始，长度 8 MiB。只读 B 内偏移 64 KiB 处的 8 KiB 时，SDK 提交的 `targetOffset` 为 `4 MiB + 64 KiB`，`length` 为 8 KiB。归还 B 时仍交回起点 4 MiB、长度 8 MiB 的原始分配。

独占和共享布局使用同一套位置描述。规划中的对象存储由分配器生成对象键，或选择正在聚合的受管对象。回读时使用已发布的位置和获准范围，无需再次申请。

#### 多个业务 Key 共用一个云对象（规划中）

Worker 对 A、B、C 分别申请 4 MiB、8 MiB 和 4 MiB。每次成功申请都产生独立的分配记录。若 `StorageAllocator` 将三笔分配放入同一云对象，三者的起始偏移可以分别为 0、4 MiB 和 12 MiB。Worker 维护各自的业务 Key、版本与位置映射，无需预先凑齐一批请求。

1. **分配与就绪。** 分配器决定布局，按数据就绪情况决定何时结束聚合并提交。申请成功只表示已预留空间。未就绪的范围不能作为有效数据提交。即使后续没有新的申请，已就绪的写入也应能继续推进。
2. **写入与发布。** TE 按确定的布局执行传输。即使后端分段上传，也须在整对象提交成功且数据可见后才能报告对应写入成功。等待超时不触发提交或取消，宿主继续保持在途资源有效。Worker 逐条核验版本和发布条件。
3. **读取与回收。** 后端支持范围读时，按 B 的授权区间读取 8 MiB。归还 B 后，A 和 C 仍可读，有效数据共 8 MiB。若保留原云对象，其大小仍为 16 MiB。分配器分别记录已归还的逻辑空间和仍被占用的对象空间，不能把中间的空洞直接当作可覆盖写入的区域。

### 4.4 模块依赖图

```mermaid
flowchart TB
    W["Worker"] --> A["StorageAllocator"]
    W --> E["TE"]
    A --> D["StorageDesc 与 Location"]
    E --> D
    A -->|按类型获取工厂| L["共用 PluginLoader"]
    L -.-> I["存储分配器实现"]
    I --> P["空间分配元数据"]
    E --> T["Transport"]
```

分配器使用持久记录恢复空间，TE 根据登记信息解释授权位置。执行端的设备连接与句柄不进入持久记录。

### 4.5 关键数据结构

#### 实例描述与容量快照

| `StorageDesc` 中的内容 | 本地文件 | NVMe 命名空间 |
| --- | --- | --- |
| 实例身份与访问范围 | 整组缓存目录所属的实例、存储类型和访问限制 | 命名空间窗口所属的实例、存储类型、授权窗口和访问限制 |
| 登记条目 | 每个目录的 `entryIndex`、根目录身份、可访问映射和文件命名规则 | 每个窗口的 `entryIndex`、子系统 NQN、NSID、稳定身份、窗口起点、长度、逻辑块大小和可达路径 |

`SpaceInfo` 中的 `capacity`、`freeBytes` 与 `maxFreeExtent` 分别表示受管容量、总可用字节数和当前可满足的最大单次申请。一次查询返回同一时刻的数值，后续并发申请可能改变结果。

#### 分配结果与存储成员

`StorageAllocator::Allocate` 成功后，宿主保存一笔 `StorageAllocator::Allocation`。其中 `location` 选定成员，`offset` 是从文件或命名空间起点计算的字节偏移，`length` 是申请成功的有效字节数。对齐填充与实际占用保存在分配器内部。宿主可从有效范围中选择子区间交付给访问方，归还时仍使用完整记录。

`Location` 只描述成员。TE 先按 `targetId` 找到目标段，再用 `locId` 查找已登记的条目。条目类型决定后续字段要求。下表对应 [TE 的 C++ 声明](../transfer_engine/详细设计.md#transferengine-公开声明)。

| 资源 | `locId` 选定的条目 | `member` 的取值 | 分配器交付的 `Location` 示例 |
| --- | --- | --- | --- |
| 本地或共享文件 | 受管目录 | `Location::File`，含目录内非零的 `fileId` | `Location{dirId, Location::File{42}}` |
| NVMe 或 NVMe-oF | 命名空间窗口 | `std::monostate`，无需补充信息 | `Location{nsId}` |
| OBS/S3（规划中） | 存储桶及获准访问范围 | `Location::Object`，含完整的 `key` | `Location{bucketId, Location::Object{"cache/42"}}` |

表中的 `dirId`、`nsId` 和 `bucketId` 均为分配器生成的 `LocationID`。`member` 一次只取一种值。只有登记条目自身足以定位成员时，分配器才省略第二个构造参数。TE 在提交 I/O 前核验条目与成员是否匹配。例如，仅传受管目录的 `locId` 无法指定某个文件。

当前 `StorageAllocator::Type` 支持 `LOCAL_DISK` 与 `NVME`。`Allocate(size, out)` 只接受大小作为分配条件。`Location::Object` 为后续接入预留，首版不提供指定对象键创建或按键访问未纳管对象的入口。

#### LocationID 编码与跨进程交付

`LocationID` 为 `uint64_t`，由 `StorageAllocator` 编码。**所有版本都将 `formatVersion` 固定在最高 4 位。** TE 先读取 `locId >> 60`，再按对应版本解析其余 60 位。遇到不支持的版本，TE 在查表前拒绝该项。首版布局如下。

| 位 | 字段 | 首版约定 |
| --- | --- | --- |
| 63–60 | `formatVersion` | 4 位，值为 1 |
| 59–16 | `reserved` | 44 位，写入 0，读取时拒绝非零值 |
| 15–8 | 内部实例编号 | 8 位，取值 1 至 255，0 保留。工厂统一管理进程内的实例编号，保留仍需恢复的绑定 |
| 7–0 | `entryIndex` | 8 位，取值 0 至 255。每个实例最多登记 256 个目录或命名空间窗口 |

`Describe()` 导出实例身份与编号的绑定。工厂从持久记录恢复已有编号，新建时检查冲突和容量。超出编号范围时返回错误，禁止截断或回绕。`OpenSegment` 交换获准条目的原编号和定位依据。即使接收方只能看到部分条目，也沿用原始 `entryIndex`。TE 在目标段中按实例编号和条目编号查表。条目不可见或 `member` 与资源类型不匹配时，TE 在提交 I/O 前拒绝该项。

例如，实例 7 的目录 1 和目录 2 都有文件 42。两个位置的 `locId` 分别为 `0x1000000000000701` 和 `0x1000000000000702`。后者按大端序编码为 `10 00 00 00 00 00 07 02`，其中首字节的高 4 位为版本 1，最后两个字节分别为实例编号 7 和条目编号 2。实例 8 的命名空间窗口 1 对应 `locId = 0x1000000000000801`，对应的 `member` 为 `std::monostate`。NVMe-oF 的多条路径共用同一条目。

`FileID` 为 `uint64_t`。每个受管目录从 1 开始独立递增，文件删除后编号永久停用。同一目录中的新文件使用新编号。不同目录中的文件可以同名，由 `locId` 中的实例编号和条目编号区分。单对象文件的区间可从偏移 0 开始，容器文件内的多个区间共用文件编号，以偏移和长度区分。

执行端在已登记的根目录下按命名规则和 `fileId` 定位文件。该规则以分配器独占目录为前提。若其他程序绕过分配器替换文件，仅凭 `Location` 无法识别任意同名替换。Transport 可按后端能力增加文件身份核验，发现不匹配时拒绝访问。

**文件与块设备的位置交付。** Worker 交付 `Location` 和获准的字节范围。文件与块设备首版消息中的这部分按 `locId`、获准起点、获准长度、文件编号的顺序写入四个 8 字节无符号大端整数，共 32 字节。文件编号槽为非零值时解码为 `Location::File{fileId}`，为 0 时解码为 `std::monostate`。接收方按登记条目校验该槽。目录只接受非零文件编号，命名空间窗口只接受 0。起点和长度由业务消息单独交付，不写入 `Location`。对象键的编码留待接入时定义。禁止直接传输 C++ 对象的内存镜像或依赖 `variant` 的分支序号。

SDK 校验范围后填写 `Request.targetOffset` 和 `Request.length`。TE 按段句柄核验提供方身份、登记代次和已开放范围。DataSystem 核验预留、对象版本和本次可访问的子区间。

**分配与访问的寿命。** Worker 在交付区间前持有对象版本及其原始分配。SDK 在打开段时获得的访问权限不包含归还权。撤销权限也不结束已经发出的 I/O。只有宿主确认所有使用都结束后，才能凭有效分配身份调用 `Free`。分配器不查询 SDK 或 TE 的运行状态。宿主向其他调用者交付获准子区间时，起点和长度以授权为限。跨进程描述不携带释放凭据、原生句柄或调用方的 `SegmentID`。区间复用后，即使文件和偏移不变，DataSystem 也须识别并拒绝来自旧预留的提交、重试和归还请求。

#### 状态与并发

| 事件 | 空间状态变化 | 对其他申请的影响 |
| --- | --- | --- |
| 预留成功 | 从空闲范围移出实际占用，记录原始区间与对齐填充 | 即使业务尚未发布，也不能再次交付 |
| 申请失败 | 撤销本次占用，保持出参不变 | 已预留的文件编号不得回绕复用 |
| 停止授权但旧访问未排空 | 宿主继续持有原分配，不调用 `Free` | 分配器仍将该范围视为在用 |
| 核验原分配并归还成功 | 结束该笔分配，清空传入的 `Allocation`。分配器负责后续物理回收 | 仅可重新分配的空间计入 `freeBytes`，旧预留由宿主拦截 |
| 归还失败 | 传入的记录与原有占用保持不变 | 不增加可用容量 |

#### 重启与恢复

`StorageAllocator` 自行持久化实例身份、条目与资源的绑定、各目录已预留的文件编号上限，以及分配、归还和未决记录。Worker 重启后，分配器须能在没有业务对象索引的情况下恢复空间占用。恢复流程按资源身份核对目录和命名空间。配置顺序变化不能改变已有位置的含义。

批量发号时先持久化新上限，再交付该批编号。重启后跳过未使用的预留编号。达到 `UINT64_MAX` 时禁止回绕。恢复时按持久记录核对受管目录、文件编号和已分配区间。若记录指向的文件缺失、实际布局与记录冲突、元数据缺失或未决写入无法排空，隔离相关范围。不得仅凭扫描到的文件名重新生成有效分配。

DataSystem 独立恢复对象版本与位置的映射。Worker 重新登记存储，SDK 重新核验提供方实例及授权。只有在原分配和副本仍有效时，Worker 才能按原坐标重新授权。空间分配记录可恢复、传输完成和用户数据持久化分别验收。

| 崩溃点 | 恢复依据 | 重启后的处理 |
| --- | --- | --- |
| 编号上限已写入，新文件尚未创建 | 目录身份与已预留上限 | 跳过未使用的编号，不向前回退 |
| 文件已出现，分配结果未确定 | 分配记录、未决记录和文件身份 | 不能从文件名推断有效占用，冲突范围先隔离 |
| 有效分配已记录，业务尚未恢复 | 原实例、条目绑定与实际占用 | 先恢复空间，宿主核实副本后再重新授权 |
| 归还中断，旧写入是否排空未知 | 归还记录及宿主提供的访问结束依据 | 证据不足时不交付该范围 |

### 4.6 组件接口设计

| 交互 | 数据载体 | 结果和责任 |
| --- | --- | --- |
| 创建入口 → 加载器 | 分配器接口与实现名 | 只加载所选实现，返回已校验的工厂 |
| 工厂 → 介质实现 | 容量、JSON 字符串 | 核验独占范围，确定编号和条目映射 |
| 介质实现 → 分配记录 | 条目、文件编号或块窗口、位置及实际占用 | 对外只交付有效字节范围，内部保留完整回收依据 |
| Worker、SDK → TE | Worker 登记 `StorageDesc`，发起方提交含 `Location`、实际偏移和长度的 `Request` | TE 按提供方的段解析成员，跨进程保留原始编号 |

#### 从分配位置到传输位置

![StorageAllocator 在两块盘之间选择位置，TE 用 Location 定位文件并按 Request 给出的范围写入](../figures/te-file-access.png)

图中，Worker 保留实例 S 中 64 MiB 区间的原始分配记录，写入方只取得获准访问的区间。数据在第二块盘的文件内从 12 MiB 开始。宿主确认分配有效并保持占用，TE 根据 S 的登记信息和文件定位信息解析写入位置。

**从分配到请求。** Worker 交付 `Location`、获准起点 `base` 和获准长度 `limit`。若某次操作从该范围内偏移 `delta` 处读写 `n` 字节，调用方先验证 `n > 0`、`delta <= limit`、`n <= limit - delta`，并检查起点和区间末端的计算不会溢出。随后填写 `targetOffset = base + delta`、`length = n`。TE 直接使用该偏移，不再加上分配起点。

例如，文件登记窗口起点为 4 MiB，分配从文件内 12 MiB 处开始。写入整个分配时，`Request.targetOffset` 为 12 MiB。后端通过 `GetRequest` 取得请求和目标 `FileDesc`。需要窗口相对偏移时，后端将 `Request.targetOffset` 减去 `FileDesc.baseOffset`，得到 8 MiB。

| 使用者 | 使用的位置 | 生命周期 |
| --- | --- | --- |
| 宿主与分配器 | 原始 `StorageAllocator::Allocation` | 从申请成功至归还。回读、部分传输或 TE 重建不改变原记录 |
| 执行方 TE | 根据本地登记或打开段取得的存储描述，按需解析文件或块成员 | 成员记录可以跨区间复用，保留记录无需持续打开文件 |
| 传输请求 | `targetId`、`location`、文件或命名空间内的绝对字节偏移和字节数 | 持有位置不延长授权或分配寿命。重新登记后须重新校验 |
| Transport | `FileDesc` 及本步成员内偏移 | 自行决定原生句柄与设备上下文的获取、复用和释放，按后端要求换算物理访问参数 |

**部分读取。** 假设要从上述分配内偏移 `delta = 64 KiB` 处读取 8 KiB。调用方传入 `targetOffset = 12 MiB + 64 KiB`。TE 核验权限和登记窗口后减去窗口起点。成员内偏移为 `8 MiB + 64 KiB`，后端实际读到文件内 `12 MiB + 64 KiB` 处。若同样的坐标描述的是块大小为 4 KiB 的 NVMe 命名空间，块后端提交起始 LBA 3088、块数 2。两种访问共用[请求准备与范围校验](../transfer_engine/SegmentManager详细设计.md#段与文件成员)。

**重新登记。** 提供方 TE 重建后重新登记仍有效的存储实例。若 SDK 的 TE 仍持有同一 `peer` 的有效引用，可以[保留段句柄](../transfer_engine/SegmentManager详细设计.md#段引用的关闭与刷新)，重新核验新实例、快照和授权后再访问。旧凭据和连接不得继续使用。若 `peer` 改变或 SDK 的 TE 重建，则需重新打开段。Worker 负责保持原分配有效并决定何时归还。`StorageAllocator` 在 `Free` 时核验原分配记录并回收空间。

Worker 向 `workerTe` 登记存储实例。SDK 在 `OpenSegment` 时取得存储描述并确定可见范围及读写权限，在 SDK 调用 Worker 的 `Create` 预留对象空间时取得本次分配的位置和长度。新建文件位于已开放的目录内时可复用原 `SegmentID`。`Location` 不能扩大段内已有权限。SDK 不创建同一空间的分配器，也无需重复登记存储。独立应用管理自己的空间时，将 `storage.Describe()` 返回的描述登记到本机 TE，通过 `LOCAL_SEGMENT` 访问该分配器交付的区间。详见 [NVMe-oF 直读示例](../transfer_engine/Transport详细设计.md#nvme-of-直读示例)。

## 5. 对外接口

### 5.1 调用接口

| 接口 | 调用方 | 频率 | 结果 |
| --- | --- | --- | --- |
| `Create`、`Describe` | 宿主 | 创建与登记时 | 实例和稳定的登记快照 |
| `Allocate`、`Free` | 原分配方 | 每笔分配 | 申请交付 `Allocation`，成功归还清空原记录 |
| `GetSpaceInfo` | 宿主 | 容量调度时 | 一致的容量快照 |

#### 申请与归还

`Describe()` 按值返回可复制的只读描述。`Allocate` 返回 `Status`，成功时通过 `StorageAllocator::Allocation` 交付原分配。`Free` 无返回值，归还成功时将传入的记录重置为 `Allocation{}`，失败时保持原样。`Location` 的公共声明见 [TE 公开声明](../transfer_engine/详细设计.md#transferengine-公开声明)。[内存申请](BufferAllocator详细设计.md#bufferallocator-接口)直接返回指针。

```cpp
/**
 * @brief Share an immutable storage registration snapshot with the transfer engine.
 */
class StorageDesc {
private:
    StorageDesc() = default;  /**< Only the allocator supplies initialized descriptors to callers. */
    struct State;
    std::shared_ptr<const State> state_;
    friend class StorageAllocator;
    friend class TransferEngine;
};

/**
 * @brief Report the current capacity and contiguous allocation limit of one storage scope.
 */
struct SpaceInfo {
    uint64_t capacity;       /**< Total managed bytes, counting each physical range once. */
    uint64_t freeBytes;      /**< Available bytes across the managed ranges. */
    uint64_t maxFreeExtent;  /**< Largest single request currently satisfiable in bytes. */
};

/**
 * @brief Reserve and release storage ranges. The caller coordinates their lifetime with active transfers.
 */
class StorageAllocator {
public:
    /** @brief Select the storage implementation for this allocation scope. */
    enum class Type { LOCAL_DISK, NVME };
    static constexpr uint64_t ALL_CAPACITY = 0;

    /**
     * @brief One complete reservation retained by the caller until Free succeeds.
     */
    struct Allocation {
        Location location;    /**< Storage member selected by this allocator. */
        uint64_t offset = 0;  /**< Byte offset from the file or namespace origin. */
        uint64_t length = 0;  /**< Usable bytes, excluding alignment padding. */
    };

    /**
     * @brief Release runtime handles after all accesses to the storage scope have ended.
     */
    virtual ~StorageAllocator() = default;

    /**
     * @brief Create an allocator for one managed storage scope.
     * @param[in] type Implementation used to manage the scope.
     * @param[in] capacity Aggregate byte limit or ALL_CAPACITY for the entire scope.
     * @param[in] extraArgs JSON object string parsed by the selected implementation.
     * @param[out] out Empty owner receiving the initialized allocator on success.
     * @return K_OK on success, K_INVALID for invalid configuration, or a setup error.
     */
    static Status Create(Type type, uint64_t capacity, const std::string &extraArgs,
                         std::unique_ptr<StorageAllocator> &out);

    /**
     * @brief Describe the initialized storage scope without reserving space.
     * @return A copyable, read-only snapshot for both registration and unregistration.
     */
    virtual StorageDesc Describe() const = 0;

    /**
     * @brief Reserve a single contiguous range in the managed scope.
     * @param[in] size Positive number of usable bytes requested.
     * @param[out] out Complete allocation on success. Unchanged on failure.
     * @return K_OK on success, K_INVALID for zero size or K_NO_SPACE if unavailable.
     */
    virtual Status Allocate(uint64_t size, Allocation &out) = 0;

    /**
     * @brief Return a complete allocation after all uses have ended.
     * @param[in,out] allocation Original allocation. Reset to Allocation{} on success.
     *                          Unchanged on failure.
     * @pre The owner has verified the current allocation and ended all access.
     * @note Physical reclamation may finish after the allocation is released.
     */
    virtual void Free(Allocation &allocation) = 0;

    /**
     * @brief Inspect available space without reserving it.
     * @param[out] info Consistent snapshot of this instance on success.
     * @return K_OK on success or an error with the output unchanged.
     */
    virtual Status GetSpaceInfo(SpaceInfo &info) const = 0;
};
```

调用示例见 [Worker 创建并登记两类资源](概要设计.md#52-接入变化)和 [SDK 使用获准位置写入](../transfer_engine/详细设计.md#set-写入存储)。

#### 业务读写与发布

**从 SDK 发起 Set。** Worker 选择目标存储并保存原始分配。SDK 以 `workerSeg`、`location`、写入起点和长度提交 `WRITE`。对 Worker 管理的本地文件，同机且具备文件访问权的 SDK TE 可以直接写入。跨机访问私有文件且允许代写时，Worker 负责准备并登记中转缓冲，Worker TE 使用交付的区间执行传输。Worker 须等网络和文件 I/O 均结束后才可复用该区间。SDK 具备访问条件时也可通过 NVMe-oF 直写命名空间。三条路径均由 Worker 发布和回收对象，见 [Set 写入 SSD](../transfer_engine/概要设计.md#set-写入-ssd)。Worker 主动把已在内存的对象写入自己登记的 SSD 时，则使用 `LOCAL_SEGMENT`。

| 阶段 | DataSystem 和资源所有者 | 分配器与 TE |
| --- | --- | --- |
| 预留 | 选定节点、存储实例和副本策略，固定源数据 | `storage.Allocate(bytes, allocation)` 在该实例内选定空间。分配失败时由 DataSystem 决定是否换位置 |
| 写入 | 保存原分配记录，核验版本、权限与有效范围，保持两端有效 | TE 解析目标，执行 `WRITE`。写入成功保证约定范围全部完成且可见 |
| 发布 | 按对象可靠性要求独立确认可选持久化，复查版本和校验结果后发布。结果不确定时保留位置并核对写入记录 | 传输完成不改变对象索引。普通写入成功不承诺掉电后可恢复 |
| 回读 | 按业务需要固定已有分配的全部或部分数据，准备 DDR 或 HBM 目标 | TE 执行 `READ`，报告逐项结果。读完只解除本次占用，原副本可以继续保留 |
| 淘汰 | 停止新访问，撤销旧授权并确认其他引用与在途操作均已结束 | 宿主向原分配器调用 `storage.Free(allocation)`。TE 无权归还业务空间 |

KV Cache 可按组回读，保留 SSD 副本供后续命中。普通对象 Spill 若要移除最后一份内存副本，须先确认 SSD 副本满足该对象的可靠性要求。两者共享空间管理和传输接口，分别维护索引、版本与回收条件。跨节点池化、容量调度和数据放置归 DataSystem，单节点分配器只在自己的受管范围内工作。

#### 本机与远端回读

读取方取得 `Location` 和获准范围，按[位置换算](#从分配位置到传输位置)计算最终字节偏移 `offset`，构造 `Request req{Request::OpCode::READ, dst, segment, offset, length}` 并填写 `req.location`。其他 TE 提供的资源使用打开该段取得的句柄，自己登记的资源使用 `LOCAL_SEGMENT`。

- **发起端可直接访问。** 执行端通过已核验的存储描述打开文件或连接命名空间。若存储由 Worker 提供，SDK 沿用 `OpenSegment` 取得的描述。
- **仅持盘方能访问。** 持盘方核验文件并执行 I/O，再通过双方可用的内存后端传输数据。

| 场景 | 谁接触底层存储 | 可执行路径 | 必要检查 |
| --- | --- | --- | --- |
| A 读取自己的 SSD | A 的本地后端 | 支持时读入 HBM，或读取到有界 DRAM 后拷入 HBM | 文件注册、设备注册、对齐、流同步 |
| B 读取 A 的私有盘 | A 的持盘服务 | A 的宿主固定源区间，后端分片读盘，经网络写入 B 的 HBM，或在 B 使用有限中转 | A 的读盘额度、B 的接收额度、逐片完成和双方排空 |
| A、B 访问同一共享文件 | 各自的存储客户端 | B 可直接访问同一文件，无需经过 A 的进程 | 共享空间身份、文件实例、客户端权限与可达性 |
| B 访问远端块区间 | 可达该命名空间的块后端 | 通过块协议提交读取，按实际支持选择 DMA 目标 | 命名空间、逻辑块大小、对齐、目标地址域 |

切换同一位置的可行路径由 TE 完成。需要改读另一份副本或重新分配目标区间时，由 DataSystem 重新选择位置，文件布局由分配器决定。文件偏移不能直接作为另一块设备的逻辑块号。

**直达条件。** 不保留常驻 DRAM 副本、请求端无主机中转、持盘端无主机中转、无设备侧二次拷贝、设备发起 I/O 是不同约束。后端分别报告实际路径与中转字节数。后端承诺直达时，须能证明完整请求范围满足直达条件。需要显式中转的路径只能使用宿主提供的可用区间。

**对齐与短读。** 需要扩大读取范围时，实际触及的字节也要在授权内。否则使用安全路径或拒绝该项。短读、缺页、校验失败均需按项返回，不能用总字节数代替每个目标页的可用性。

### 5.2 部署与初始化参数

Worker 调用 `StorageAllocator::Create(type, capacity, extraArgs, out)`。工厂按 `type` 选择实现，具体实现解析 JSON 字符串，核验管理范围并在内部建立或恢复实例与目录或命名空间的绑定。`capacity` 支持以下两种容量模式。

| 容量参数 | 一组本地目录 | 一组 NVMe 命名空间 |
| --- | --- | --- |
| 正数 | 全部目录合计的字节上限。例如两块盘共用 1 TiB 预算 | 所有受管窗口合计的字节上限 |
| `StorageAllocator::ALL_CAPACITY` | 使用这组目录的全部可管理容量。多个目录共享同一份可用空间时只计一次 | 合计各命名空间获准管理的容量，重复路径只计一次 |

调用方使用具名常量 `StorageAllocator::ALL_CAPACITY`，示例声明以 `0` 表示该模式。此模式只取消额外的实例容量上限，仍受受管边界、文件系统配额、预留和对齐限制。它既不扩大授权，也不预占所有空闲字节。具体申请仍以当时能否取得足够的连续空间为准。

- **本地多盘。** 例如将 Worker 字符串配置 `{"directories":["/mnt/nvme0/cache","/mnt/nvme1/cache"]}` 直接作为 `extraArgs` 传入。`LOCAL_DISK` 实现核验目录及其管理权。若其他实例仍在管理同一目录或存在重叠的管理范围，创建失败。每次分配后交付的文件位置使用 `LOCAL_FILE` 访问语义。
- **命名空间。** `NVME` 实现从专用配置取得各个命名空间及管理范围，逐项核验设备身份、容量和逻辑块大小。可通过 NVMe-oF 访问同一范围。增加可达路径不会再创建一份分配记录。

`extraArgs` 顶层须为 JSON 对象，键名由各实现定义。配置非法返回 `K_INVALID`，初始化失败时回滚并保持输出为空。字符串只在创建时解析。

### 5.3 环境变量

公共接口不新增环境变量。目录或命名空间配置经 `extraArgs` 传入。

## 6. 约束与风险

### 6.1 约束

| 序号 | 约束 | 违规后果 | 责任方 |
| --- | --- | --- | --- |
| 1 | 目录独占管理，物理窗口不可重复分配 | 同名替换或交叠写入导致不同对象互相覆盖 | 分配器与部署方 |
| 2 | 编号稳定，先持久化编号上限再发号 | 重启后同一位置可能指向新文件 | 分配器 |
| 3 | 回收时核验原分配，调用前排除旧访问 | 重用相同坐标时无法分辨旧操作 | 原宿主与分配器 |

### 6.2 性能与资源上限

容量按唯一管理范围统计。对比多盘分配时同时记录实际占用、有效载荷、最大连续区间、分配时延及各盘负载。将文件创建和空间元数据写入耗时与 TE 传输耗时分开统计。单次申请不能拼接多个窗口，容量不足时返回 `K_NO_SPACE`。

### 6.3 风险与诊断

恢复异常时按实例、条目和文件编号或命名空间身份核对绑定，再检查区间及未决记录。分别记录无法确认旧访问结束的范围与恢复冲突的范围。只凭设备重新连通或文件名相同不能解除隔离。

## 7. 落地步骤

TE 的 P0 回环可验证位置解析。P1、P2 分别验证内存后端，文件与命名空间的真实读写能力在存储专项中验证。

| 阶段 | 交付内容 | 完成判据 |
| --- | --- | --- |
| 基础验证 | 实例编号、条目、位置编码和容量记账 | TE P0 模拟存储可区分同偏移不同成员 |
| 存储专项 | 文件及命名空间实现、空间记录持久化和恢复 | 分别通过多盘、编号恢复、并发分配和故障注入测试 |
| 宿主联调 | SDK 与 Worker 预留、传输、发布和回收 | 同机、跨机及设备直达分别验证，未排空范围不能复用 |

## 8. 测试方案

### 8.1 单元测试

- 单独创建 `LOCAL_DISK` 实例，检查未加载 NVMe 实现或 TE 的传输插件。复用同一工厂对已被占用的目录再次创建实例，验证独占检查仍然生效。

验证 `LocationID` 的版本位、保留位、实例编号与条目边界，以及文件与块设备 32 字节位置消息的编解码。验证文件编号槽为 0 时得到 `std::monostate`，非零时得到带原编号的 `Location::File`。拒绝目录缺少文件编号、命名空间携带文件编号、成员类型与登记条目不符的请求。对首版最大合法编号和超范围输入分别验证往返一致与拒绝。构造总空闲量足够但没有单个连续区间的场景，检查申请失败且占用和输出保持不变。

### 8.2 集成与系统测试

| 测试 | 对应用例与目标 | 验收范围 | 预期行为 |
| --- | --- | --- | --- |
| IT1a | UC1，目标 2 |  容量与分配 | 分别验证正数上限和 `ALL_CAPACITY`。同一文件系统的多个目录不得重复计算可用空间。并发预留互斥，失败不扣减容量。归还不完整区间时记录和占用保持不变。成功归还后原记录清空，重复归还不增加可用容量 |
| IT1b | UC1，目标 2 |  目录管理权 | 第二个实例不能接管仍由原实例管理的目录。同一实例可管理多块盘上的专用目录。授权 SDK 可直接读写已有文件的获准区间 |
| IT2a | UC2，目标 3 | 多盘与动态文件 | 两个目录下同名、同偏移的数据分别读回。同一目录创建同名文件时拒绝覆盖。删除文件后新建文件不复用旧编号。区间复用后由 DataSystem 拒绝旧预留的访问 |
| IT2b | UC2，目标 3 | NVMe 与 NVMe-oF | 同一实例下两个命名空间的相同偏移分别读回，切换路径不改变分配。校验非零受管起点、块大小、对齐、越界与授权 |
| IT2c | UC2、UC3，目标 3、4 | 独占与共享文件 | 在同一目录中先单独写 A 并回读，再写 B。独占时文件编号不同，共享时同一文件内区间不重叠。两种布局下归还 B 后再次读取 A，内容保持一致 |
| IT3a | UC3，目标 4 |  重启恢复 | 不加载业务索引，颠倒两个条目的配置顺序后恢复占用和原编号。跳过已预留的文件编号。恢复记录与现有文件冲突时隔离受影响范围。DataSystem 在恢复对象映射时拒绝旧预留的迟到写入请求 |
| IT3b | UC3，目标 4 |  登记与退出 | 分别用原描述、副本和同一实例重新导出的描述注销。临时描述销毁后登记仍有效。错误实例或不匹配的描述不能注销原登记。在途访问排空后可重试。注销不释放空间，TE 重建后重新登记可读取原分配 |
| IT3c | UC3，目标 4 |  传输与回收 | 本机和跨 Worker 回读均验证字节内容、可见性、直达能力与部分失败。异步超时保留在途范围。写入和持久化分别验收 |

### 8.3 性能与恢复验证

在固定总容量、并发度和对象大小下比较单盘与多盘的负载分布和 P99 分配时延。分别在编号持久化、文件创建、分配和归还期间注入中断，逐项核对第 4.5 节的恢复结果。命名空间切换路径后，复查占用、字节内容与授权范围。

具体 I/O 适配见 [SSD 与块设备](../transfer_engine/Transport详细设计.md#ssd-与块设备)，仅 SSD 驻留时的跨 Worker 回读见[总体设计第 3.4 节](../概要设计.md#34-选中远端-ssd-后的回读)。
