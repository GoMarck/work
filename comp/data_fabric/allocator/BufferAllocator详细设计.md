# BufferAllocator 详细设计

| 属性 | 内容 |
| --- | --- |
| 创建 / 修改 | 2026-12-15 / 2026-12-28 |
| 阶段 | 固定容量与布局、对象复用、FabricMem 多设备验证 |
| 前置 | [Allocator 概要设计](概要设计.md#21-设计目标与问题映射) · [TE 登记与段访问](../transfer_engine/详细设计.md#内存登记与段访问) |

## 1. 需求背景与目标

Worker 需要在多块内存上反复申请对象。如果对象归还时同时解除 HIXL 注册，下一次分配就要再次准备设备资源。将原生大块的登记与对象的使用期分开，可以在大块布局稳定时长期复用登记。

`BufferAllocator` 为 Worker、推理框架等宿主管理本地缓存空间，配合 TransferEngine（TE）和规划中的 MemoryEngine 使用。**`Allocate(size)` 返回一段连续内存的首地址。宿主保存该地址和请求长度，用原地址调用 `Free(addr)`。**

宿主通过 `te.RegisterMemory(allocator.Describe())` 一次登记实例中已就绪的所有大块。对象分配后，TE 按对象地址和长度复用整块登记。两类分配器的分工见 [Allocator 概要设计](概要设计.md#22-设计原则与职责边界)，位置交付与请求字段见 [TE 资源寻址](../transfer_engine/概要设计.md#一项请求如何定位两端)。

| 序号 | 继承的概要目标 | 本模块的验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 分开内存分配与传输登记 | 一次描述包含全部就绪大块。归还和重新申请对象不增加原生注册次数 | 基础与多设备验证 |
| 3 | 交付指定范围 | 宿主保留原指针和长度，按授权交付子区间 | TE 联调 |
| 4 | 旧访问结束后再复用 | 等待超时仍保留在途区间，原宿主确认全部访问结束后再归还 | 并发与故障验证 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 维护方 | 范围与有效期 |
| --- | --- | --- |
| 原生大块 | 分配器 | 在创建时取得，持有到宿主确认可以销毁实例。各块地址可以不相邻 |
| `MemoryDesc` | 分配器生成，宿主传递 | 描述当前所有就绪大块，复制描述不延长原生资源的寿命 |
| 对象区间 | 分配器划分，宿主持有 | 一次申请位于一块连续内存内，原首地址用于归还 |

### 2.2 本模块职责

#### 原生资源获取与空间管理

`BufferAllocator` 的实现分开处理两个问题。

| 内部职责 | 处理内容 | 变化示例 |
| --- | --- | --- |
| 原生资源获取 | 在正确的运行时上下文中申请、映射和释放资源，保留对称释放所需的信息 | SHM 使用共享映射，FabricMemory 在相应设备上下文中申请主机内存，HBM 由设备运行时分配 |
| 空间管理策略 | 维护可用范围、对齐、实际占用与归还记录，按负载选择分配方式 | 变长对象可复用 DataSystem 的 jemalloc 分配逻辑，定长 KV Cache 块可使用空闲链表 |

`Free` 归还的是本次申请对应的区间。池内对象归还后，底层大块仍可用于其他对象，原有的 TE 登记继续有效。TE 负责探测 NUMA 分布、验证可用传输后端，分配策略无需维护传输拓扑。

同一范围同时只能有一个分配器决定哪些字节可以再次分配。池记录每次申请所属的大块、实际占用和归还位置。对象不能跨越两个独立大块。若两个大块各剩 3 MiB 的连续空间，一次 4 MiB 的申请无法由这两个区间拼成。固定容量的池找不到合适范围时返回 `nullptr`。

### 2.3 协作方职责

| 事项 | 归属 | 交接条件 |
| --- | --- | --- |
| 内存类型、NUMA 与设备访问能力核验 | TE 及其后端 | 读取分配属性，在登记阶段核验。外部内存可直接走 TE 的范围列表入口 |
| 对象版本、对外授权、何时归还 | Worker 或应用 | 保持对象和大块有效，所有使用结束后交还原地址 |

[MemoryEngine](../memory_engine/README.md) 后续可协调跨节点内存访问，实际分配和回收仍由资源所在节点执行。

## 3. 典型使用场景（UseCase）

### 3.1 Worker 建池和复用对象

```mermaid
flowchart LR
    A["Worker"] -->|创建与申请| B["BufferAllocator"]
    B -->|大块描述与对象首地址| A
    A -->|传递描述与提交读写| T["TE"]
```

| 操作 | 成功后调用方得到什么 | 异常时如何处理 |
| --- | --- | --- |
| 创建与描述 | 一份覆盖全部大块的快照，可按块初始化后交给 TE | 创建失败不交付实例，登记失败不开放该池 |
| 对象申请 | 原首地址，配合申请时的长度提交读写 | 找不到连续区间时返回 `nullptr`，现有对象继续有效 |
| 对象归还与退出 | 归还对象后复用大块。退出时另行注销整批登记 | 在途或注销忙时保留资源，不能提前释放底层内存 |

### 3.2 用例总表

| 用例 | 使用者 | 场景 | 需要什么 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker | 多设备建池 | 目标 1，准备大块并复用登记 | [FabricMem 多设备分配](#fabricmem-多设备分配) | IT1 |
| UC2 | Worker 或框架 | 对象读写 | 目标 3，传递子区间 | [分配与归还](#分配与归还) | IT2 |
| UC3 | 资源所有者 | 并发回收或退出 | 目标 4，保证旧访问结束 | [登记与回收](#登记与回收) | IT3 |

## 4. 方案设计

### 4.1 类图

```mermaid
classDiagram
    class BufferAllocator {
        +Create(type, capacity, extraArgs, out) Status
        +Describe() MemoryDesc
        +Allocate(size) void#42;
        +Free(addr) void
    }
    class MemoryDesc {
        +blocks
    }
    BufferAllocator ..> MemoryDesc : 返回快照
    MemoryDesc *-- Block : 保存属性
    Block --> SharedMapping : 可选映射
```

`Create` 按 `Type` 选择子类。各实现通过同一基类交付地址。`Block` 和 `SharedMapping` 是 `MemoryDesc` 的嵌套值类型。快照中保存的地址和文件描述符均为借用。

### 4.2 开发视图

`allocator/` 与 `transfer_engine/`、`plugin/` 同级。BufferAllocator 的创建入口通过共用加载框架选择具体实现，设备 SDK 依赖留在相应插件中。原生内存的申请与回收由分配器负责，TE 内部的 Platform 在登记时按需补充探测。以下为分配器内部的建议布局。

```text
allocator/
├── include/       BufferAllocator 与公共 MemoryDesc
├── buffer/        创建入口、布局检查、区间分配与归还
│   └── native/    SHM、FabricMemory 和设备内存的对称获取与释放
└── tests/         布局、空间复用、失败回滚与登记联调
```

#### 按类型装配内存分配器

`BufferAllocator::Create` 先按 `type` 确定实现，再向[共用加载器](../plugin/详细设计.md#51-调用接口)请求 `BufferAllocatorFactory`。以 SHM 为例，插件在自己的实现文件中导出一次。

```cpp
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "shm", ShmAllocator);
```

框架在首次加载前校验 SHA-256。工厂以 `capacity` 和 `extraArgs` 创建新实例，完成原生资源获取和布局初始化后才向宿主交付。加载或初始化失败时，释放本次取得的资源，返回原始 `Status`。已成功加载的库和工厂可复用，各实例各自持有大块、映射和空闲区间。分配器创建不触发 TE 登记或任何 Transport 的启动。

### 4.3 关键交互

#### FabricMem 多设备分配

##### 按设备创建独立大块

DataSystem 的 `HccsFabricMem` 模式按 Worker 现有设备列表和容量建池。使用 ADXL 静态分配接口前须准备 ACL 设备上下文和进程级虚拟内存管理器。分配器可复用启用 FabricMem 的 HIXL 初始化路径完成准备，无需先启动 TE 的 HIXL Transport。内存获取与传输注册分别完成。

1. Worker 将 `shared_memory_size_mb` 换算为字节，按 `ascend_device_ids` 的原始顺序交付逻辑设备列表。列表非空、无重复，设备均可见。总容量必须是设备数乘以 1 GiB 的正整数倍，配置不合法时在分配前报错。
2. 每个配置设备取得一个等大的原生大块，块数由设备列表决定，不受 `arena_per_tenant` 或注册策略影响。各块的虚拟地址可以不相邻。分配设备会影响内存放置，同一 NUMA 节点可以对应多个设备。
3. 初始化中途失败时，撤销本批已取得的资源。若底层清理尚未完成，保留记录并隔离相关范围，禁止重新交付。

大块是登记和复用的单位。每次业务 `Allocate` 仍只交付一段连续的对象空间。

##### 每块登记一次，按对象重复使用

```mermaid
sequenceDiagram
    participant W as Worker
    participant A as BufferAllocator
    participant T as TransferEngine
    W->>A: Create 指定类型、容量和专用配置
    A-->>W: 返回已初始化的分配器
    W->>A: Describe 读取已就绪的大块信息
    A-->>W: 返回一个 MemoryDesc
    W->>T: RegisterMemory 传入 MemoryDesc
    loop 描述中的每个大块
        T->>T: 复用分配属性并向适用后端登记
    end
    T->>T: 核验所有大块是否满足后端要求
    T-->>W: 返回整批登记成功
    loop 每个对象的生命周期
        W->>A: Allocate 申请对象空间
        A-->>W: 返回对象首地址
        W->>W: 持有对象并确认可访问范围
        W->>T: TransferSync 使用对象地址和长度
        T-->>W: 传输结束
        W->>W: 停止旧提交与重试并确认所有访问和引用结束
        W->>A: Free 传入原首地址
    end
    Note over W,A: 停止新分配，等待所有对象归还
    W->>T: 用原 MemoryDesc 调用 UnregisterMemory
    T->>T: 停止整批新访问并逐块排空和注销
    T-->>W: 确认整批注销成功
```

Worker 配置 16 个设备、总容量 256 GiB 时，分配器准备 16 个独立的 16 GiB 大块。下表给出默认仅向原分配设备注册时其中三块的使用方式。显式启用全量注册后，分配器仍交付相同的 16 块，HIXL Transport 负责[每块与全部引擎的绑定](../transfer_engine/详细设计.md#hccsfabricmem-的分块与引擎绑定)。

| 分配设备 | 原生内存 | HIXL 注册 | 池内对象示例 |
| --- | --- | --- | --- |
| 0 | 第 0 块，16 GiB | 引擎 0 | 对象 A 占 4 MiB，对象 B 占 8 MiB |
| 3 | 第 3 块，16 GiB | 引擎 3 | 对象 C 占 4 MiB |
| 15 | 第 15 块，16 GiB | 引擎 15 | 对象 D 占 2 MiB |

**登记。** 宿主调用一次 `te.RegisterMemory(allocator.Describe())`。TE 直接使用大块的类型、分配设备和已知映射信息，按需通过 `Platform` 获取主机 NUMA 分布等缺失信息。Transport 在注册时确认自身访问条件。每块至少有一个后端就绪才能发布。可选后端明确不支持时仅排除该路径。实际探测或原生注册出错时，TE 回滚本批新增登记并返回原错误。宿主只检查整批登记结果。

- [SHM Transport](../transfer_engine/详细设计.md#shm-建链与一次拷贝) 核验目标共享对象、完整映射、连续偏移和权限。首次选中该路径时由两端后端完成 FD 传递和映射，宿主无需处理建链。发起方可直接使用未登记的普通 DDR。
- `HccsFabricMem` 模式下，HIXL Transport 默认按分配器给出的原始逻辑设备注册。显式全量模式按配置绑定全部引擎。任何规定的绑定失败均使该批失败。TE 不从当前设备或 NUMA 节点推断归属。

**重建 TE。** Worker 保持分配器、大块和必要的运行时环境有效。停止新访问并确认旧登记已经解除后，向新 TE 提交原有大块的 `MemoryDesc`。[HIXL Transport](../transfer_engine/详细设计.md#引擎与内存的归属) 在自身引擎上重新登记。分配器无需重新分配大块，也不持有传输引擎或注册句柄。

**对象分配。** Worker 沿用现有的轮转分配方式，每个大块对应一个 arena。起始块空间不足时按现有顺序尝试其他满足条件的块。对象归还给实际分配它的块。TE 按对象地址找到覆盖它的登记，HIXL 复用已保存的引擎和句柄。TE 无需感知 arena，Transport 无需查询分配器的空闲表。

**回滚。** 若第 4 块登记失败，TE 回滚本次新增的登记，宿主不开放该池。仅在每块均确认无在途访问、注册已清理后，才可释放该块。无法确认是否仍被设备访问的块保留原分配并隔离。

#### 调用方复用已登记的收发区

独立应用或 SDK 可以在初始化时创建 `BufferAllocator`，调用 `te.RegisterMemory(allocator.Describe())` 登记底层大块，随后按请求申请区间。写入时由调用方按需拷入数据并提交该区间的首地址。读取时由调用方在传输成功后取用或拷出数据。确认相关访问和业务使用都已结束，才可归还区间。销毁底层大块前须先注销登记。详见[发起方缓冲的登记要求](../transfer_engine/详细设计.md#发起方缓冲的登记要求)。

#### 分配与归还

```mermaid
sequenceDiagram
    participant W as 宿主
    participant A as BufferAllocator
    participant T as TE
    W->>A: Allocate 申请连续区间
    alt 找到可用范围
        A->>A: 标记实际占用
        A-->>W: 返回首地址
        W->>T: 使用原地址或获准的子区间
        T-->>W: 本次传输结束
        W->>W: 确认所有其他使用已结束
        W->>A: Free 交还原地址
        A->>A: 将实际占用归还所属大块
    else 无合适范围
        A-->>W: nullptr
    end
```

#### 登记与回收

对于框架已有的 DDR 或 HBM，应用用 `std::vector<std::pair<void *, size_t>>` 收集各范围的首地址和字节数，调用 `te.RegisterMemory(ranges)`。注销时传入同一批范围。

两种登记方式均可省略第二个参数 `mode`，默认允许对端读写。宿主可传入 `Permission::RDONLY` 或 `Permission::WRONLY` 限定方向。同一批次共用一个模式。TE 通过 `RegisterBuffer` 的 `peerPermission` 传递对端权限上限。该上限不改变本地访问能力，也不写入 `MemoryDesc`。TE 在[打开段时](../transfer_engine/详细设计.md#发布与授权)确认对端的实际权限。[TE 登记流程](../transfer_engine/详细设计.md#登记和注销已有内存)与 [HIXL 接入](../transfer_engine/详细设计.md#hixl)分别定义通用登记和后端注册条件。

- **复用对象空间。** `TransferAsync` 受理后，`Wait` 超时不会取消传输，`Wait(batchId, requestIds[i])` 确认单项终态前仍可能有访问。宿主必须保持相关内存有效。单项终态只解除该项占用。`Request.source` 可指向已登记范围内部。宿主固定对象版本，校验读写范围。归还前须停止旧请求的提交与重试，确认所有排队任务、在途传输和业务引用均已结束。下一次分配使用新的对象身份。硬件凭据不能限制到授权范围时，跨隔离域访问应走受信代理或拒绝。
- **注销大块。** 池停止接收申请且所有对象均已归还后，宿主用原快照调用 `te.UnregisterMemory(desc)`，由 TE 阻止新访问并排空相关引用。大块布局和分配属性不变时可直接调用 `te.UnregisterMemory(allocator.Describe())`。返回 `K_NOT_READY` 时保持整批内存有效，待访问排空后用原输入重试。一个 TE 实例注销成功不影响其他实例。
- **释放大块。** 宿主确认各实例均已注销、视图已归还、其他设备访问均已结束后，由原所有者逐块释放。地址再次使用时重新登记，旧的授权和注销重试不得作用于新分配。

### 4.4 模块依赖图

```mermaid
flowchart TB
    W["宿主"] --> A["BufferAllocator"]
    W --> T["TE"]
    A --> D["MemoryDesc"]
    T --> D
    A -->|按类型获取工厂| L["共用 Loader"]
    L -.-> I["内存分配器实现"]
    I --> M["共享映射或设备运行时"]
```

分配器记录分配时的上下文，TE 核验并登记。双方只共享描述定义，TE 重建不要求重新分配大块。

### 4.5 关键数据结构

#### MemoryDesc 与大块初始化

`MemoryDesc` 是分配器与 TE 共用的公开值类型。`Describe()` 按值返回所有就绪大块的快照。宿主可直接调用 `te.RegisterMemory(memory.Describe())`，也可在登记前遍历 `blocks` 初始化对应内存。读取描述不触发原生内存分配、设备探测或后端注册。

以下 C++17 类型定义放在双方共用的头文件中，位于 `datasystem::transfer` 命名空间。

```cpp
struct MemoryDesc {
    enum class Kind { DRAM, HBM };

    struct SharedMapping {
        int fd;           // Borrowed descriptor in the allocating process.
        uint64_t offset;  // Byte offset of addr in the shared object.
    };

    struct Block {
        void *addr;       // Base address of the native block.
        size_t size;      // Contiguous byte count starting at addr.
        Kind kind;        // Physical memory type.
        std::optional<int32_t> deviceId = std::nullopt;  // Allocation device, if applicable.
        std::optional<SharedMapping> shm = std::nullopt; // Shared mapping, if available.
    };

    std::vector<Block> blocks;  // All initialized native blocks of this allocator.
};
```

每个大块必须有非空的 `addr`、正数 `size` 和明确的 `kind`。首版按以下规则填写已知属性。

| 内存来源 | `kind` | `deviceId` | `shm` |
| --- | --- | --- | --- |
| 基于文件描述符的共享内存 | `DRAM` | 留空 | 本进程借用的文件描述符和块首地址对应的映射偏移 |
| Ascend FabricMemory | `DRAM` | 原始分配设备 | 仅在另有可核验的共享映射时填写 |
| 设备内存 | `HBM` | 所属设备 | 留空 |

`deviceId` 由分配方按分配时的运行时上下文填写。TE 直接使用该值，无需反查分配器或重复探测。`shm.fd` 仅表示本进程内可用于共享数据的映射，纯记账 FD 不填。分配方须保持 FD、原映射及范围有效，直到相关登记解除。快照副本不拥有 FD。跨进程传递由 SHM Transport 负责。

快照只复制元数据。宿主可以读取字段，登记和注销须使用原描述或同一批大块的等价副本，不改写分配属性。描述中不含对象索引、池内分配状态、设备注册句柄和协议可用性。

#### 状态与并发

| 资源 | 分配器维护的信息 | 并发时必须保证的行为 |
| --- | --- | --- |
| 原生大块 | 基址、容量、介质、创建上下文和释放依据 | 固定布局下只交付全部就绪的大块，宿主保证销毁不与读取描述或登记并发 |
| 对象区间 | 所属块、申请首地址、实际占用与空闲范围 | 两次成功申请不能重叠。归还对其他申请可见时，原记录必须已退出在用集合 |
| 传输登记 | TE 持有后端登记，分配器保留原生大块 | 对象归还不触发注销，注销完成不代替对象归还 |

申请失败不改变可分配范围。空间充足时，从同一块中取得满足对齐的连续区间，将实际占用从空闲范围移出后交付。归还以原首地址恢复实际占用，不能只按最后一次传输的长度回收。进程重启后旧虚拟地址不能作为新分配使用。

### 4.6 组件接口设计

| 交互 | 输入 | 输出和失败处理 |
| --- | --- | --- |
| 创建入口 → 加载器 | 分配器接口与实现名 | 返回已校验的工厂，未选实现不加载 |
| 工厂 → 具体实现 | 总容量、JSON 配置 | 校验布局后初始化。中途失败清理本批已取得的原生资源 |
| 原生资源获取 → 空间管理 | 已就绪的大块范围与释放上下文 | 空间管理仅在已交付范围内分配，底层释放由取得资源的实现完成 |
| 实现 → 宿主 → TE | `Describe()` 返回的 `MemoryDesc` | 宿主传入整批描述，TE 按块核验，分配器不调用后端注册接口 |

## 5. 对外接口

### 5.1 调用接口

| 接口 | 调用方 | 频率 | 结果 |
| --- | --- | --- | --- |
| `Create`、`Describe` | 宿主 | 建池与登记时 | 已初始化实例、按值返回的描述 |
| `Allocate`、`Free` | 资源所有者 | 每次对象申请与归还 | 首地址或 `nullptr`，归还无返回值 |

宿主通过 `BufferAllocator::Create(type, capacity, extraArgs, out)` 创建实例。工厂按 `type` 选择具体子类。该实现解析 JSON 字符串，核验容量、设备和布局约束，完成初始化后通过基类接口交付实例。业务只需调用 `Allocate` 和 `Free`，不依赖子类或池的组织方式。

#### BufferAllocator 接口

```cpp
class BufferAllocator {
public:
    enum class Type { SHM, FABRIC_MEMORY, DEVICE };

    virtual ~BufferAllocator() = default;

    /**
     * @brief Create and initialize an allocator for local memory.
     * @param[in] type Implementation used to obtain memory.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON object string parsed by the selected implementation.
     * @param[out] out Empty owner receiving the initialized allocator on success.
     * @return K_OK on success, K_INVALID for invalid configuration, or a setup error.
     */
    static Status Create(Type type, uint64_t capacity, const std::string &extraArgs,
                         std::unique_ptr<BufferAllocator> &out);

    /// @brief Describe the initialized native blocks without allocating object space.
    /// @return A snapshot of all initialized blocks and their known attributes.
    virtual MemoryDesc Describe() const = 0;

    /// @brief Allocate one contiguous range from an initialized block.
    /// @param[in] size Positive number of requested bytes.
    /// @return The allocation base, or nullptr if no suitable range exists.
    virtual void *Allocate(size_t size) = 0;

    /// @brief Return a live allocation to the issuing allocator.
    /// @param[in] addr Original allocation base. A null pointer is a no-op.
    /// @pre All uses have ended. Return each allocation exactly once.
    virtual void Free(void *addr) = 0;
};
```

`Create` 报告配置、运行时和原生资源初始化错误。`Allocate` 只在已就绪的大块内寻找空间。对正长度申请，`nullptr` 表示当前无法提供所需的连续区间。成功时返回的指针属于原地址域，HBM 地址须通过相应的设备访问机制使用。

宿主保留申请首地址和长度，即使传输只使用其中一个子区间，归还时仍传入原首地址。`Free(nullptr)` 不执行操作。调用方负责排空所有访问，禁止交回内部地址、跨实例归还或重复归还。同址复用后，指针值无法区分前后两次分配。归还对象不撤销大块登记。

#### 按块初始化并登记

下面的示例在 Worker 初始化时按块建立映射索引或准备设备环境。它使用已创建的 `BufferAllocator` 实例，`InitAndRegister` 是宿主侧辅助函数。回调只在初始化阶段运行，返回 `Status`。某一块初始化失败时，宿主清理已完成的初始化工作，整批不登记。应用须在登记前完成所需的设备同步。遍历大块不授予覆盖池内元数据或在用对象的权限。

```cpp
template <typename InitBlock>
Status InitAndRegister(TransferEngine &te, const BufferAllocator &memory,
                       InitBlock &initBlock)
{
    const auto desc = memory.Describe();
    for (const auto &block : desc.blocks) {
        auto status = initBlock(block);
        if (!status.IsOk()) {
            return status;
        }
    }
    return te.RegisterMemory(desc);
}
```

### 5.2 部署与初始化参数

**内存类别与实现类型。** 内存按介质分为主机 DRAM（DDR）和设备 HBM。`Type` 选择资源的获取方式，不能用来断言传输协议可用。下表中的 JSON 字段用于演示各实现的配置差异。

| `Type` | 内存类别 | `extraArgs` 示例 | 创建时检查 |
| --- | --- | --- | --- |
| `SHM` | DRAM | `{}` | 共享映射和容量约束。共享方式不改变介质类别 |
| `FABRIC_MEMORY` | DRAM | `{"deviceId":3}`（单设备示例） | Worker 多设备配置须保留完整的有序设备列表，按设备等分容量 |
| `DEVICE` | HBM | `{"deviceId":0}` | 指定设备的运行时与内存约束 |

`capacity` 为实例可管理的总字节数，必须大于零。`type` 和 `capacity` 由工厂参数提供，所选实现只在创建时解析 `extraArgs`。JSON 顶层须为对象，缺少必填字段、字段类型错误或配置不合法时返回 `K_INVALID`。创建失败时清理本次取得的资源，保持空出参。

### 5.3 环境变量

公共接口不新增环境变量。宿主在创建时传递配置，设备上下文由相应实现核验。

## 6. 约束与风险

### 6.1 约束

| 序号 | 约束 | 违规后果 | 责任方 |
| --- | --- | --- | --- |
| 1 | 一次对象申请不跨大块 | 单次登记无法覆盖该范围 | 分配器 |
| 2 | 记录实际分配设备，不能用登记线程所在设备替代 | 选错引擎或注册失败 | 分配器记录，TE 核验 |
| 3 | 先结束所有使用，再用原地址归还一次 | 新对象被迟到访问覆盖，或重复归还 | 宿主 |

### 6.2 性能与资源上限

**性能目标。** 按设备分块为并发请求提供多个可独立执行传输的引擎，避免所有对象集中在单个引擎上。在 [16 个设备均分 256 GiB](#fabricmem-多设备分配)且仅在原分配设备注册的配置中，Worker 调用一次 `RegisterMemory`，TE 建立 16 条大块登记，HIXL 完成 16 次原生注册。对象复用不增加注册次数。一次对象传输只使用所属块的注册，单个对象的带宽不会自动叠加多个引擎的带宽。

### 6.3 风险与诊断

总空闲量足够但申请失败时，核对每块最大可用连续区间和对齐损耗。登记失败时区分原生分配失败、设备归属不符和后端注册错误。释放失败时保留资源及其上下文，避免把仍可能被设备访问的范围重新交付。

## 7. 落地步骤

| 阶段 | 交付内容 | 完成判据 |
| --- | --- | --- |
| 基础分配 | 固定大块布局、工厂、描述和指针接口 | 非法配置、碎片、并发分配与回收测试通过 |
| TE 联调 | 在 TE P0 主机路径验证批量登记、读写和退出 | 对象复用不触发重复登记，注销忙时保留大块 |
| 多设备 | 配合 TE P1 验证 FabricMem 与 HIXL | 注册次数、设备归属和异常回滚符合预期 |

## 8. 测试方案

### 8.1 单元测试

- 不创建 TE，连续创建两个 SHM 分配器，检查同一工厂生成独立实例。使一次初始化失败，确认另一实例仍可申请和归还空间。核对整个过程中未加载同名 SHM Transport。

- 申请后验证首地址和有效长度。空间不足时返回 `nullptr`，不影响在用对象。用原首地址归还后，空间可复用。验证 `Free(nullptr)` 不改变占用。
- 按类型传入 JSON 字符串。验证零容量、非对象 JSON、缺少所需参数及错误类型均不会交付实例。创建成功后只用基类申请和归还。

- 构造两个各余 3 MiB 的大块，申请 4 MiB 应失败。并发申请、归还多个不同尺寸的区间，检查在用范围不重叠、占用记录与实际分配一致。

### 8.2 集成与系统测试

| 测试 | 用例与目标 | 验证方法和断言 |
| --- | --- | --- |
| IT1 | UC1，目标 1 | 在 16 个设备上申请 256 GiB，检查 `Describe()` 返回的单份描述覆盖 16 块内存，每块 16 GiB、设备归属正确、地址范围互不重叠。对不等分或不满足对齐的容量，确认未发生原生分配。设备 3 分配、设备 7 的线程登记时，默认只在设备 3 对应的引擎上注册。再显式启用全量注册，检查大块和引擎数量均不变。两次建池的原生注册次数分别为 16 和 256，反复申请和归还 4 MiB 对象不增加注册次数。 |
| IT2 | UC2，目标 3 | 交错访问不同块的对象，核对每个对象使用的引擎、范围、数据内容和完成状态。拒绝跨块请求，内部地址不能用于注销。 |
| IT3 | UC3，目标 4 | 注入部分分配失败、HIXL 绑定失败、可选后端原生注册错误、批内单块注销忙和迟到完成。验证登记失败整批回滚、注销忙时保留整批并可重试。不得提前释放或重复归还。同一块由两个实例登记时，两份登记均结束后才能释放。 |

### 8.3 性能与恢复验证

- 固定总容量、请求大小和并发度，对比单设备与多设备的吞吐、P99 时延、各引擎负载分布、初始化时间和稳态注册次数，核实多设备带来的实际收益。

销毁并重建 TE，保留原分配器并重新登记原快照。确认对象地址及内容保持不变，旧 TE 的句柄不能继续访问。
