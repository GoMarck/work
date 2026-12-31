# BufferAllocator 详细设计

| 属性 | 内容 |
| --- | --- |
| 创建 / 修改 | 2026-12-15 / 2026-12-31 |
| 阶段 | 单租户固定容量建池、jemalloc 分配与归还、多设备登记与复用 |
| 前置 | [Allocator 概要设计](概要设计.md#21-设计目标与问题映射) · [TE 登记与段访问](../transfer_engine/SegmentManager详细设计.md#内存登记与段访问) |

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
| 登记范围 | 宿主传递，TE 登记 | 一个 `MemoryDesc::Block` 描述一段连续的原生地址。SDK 的整池映射只产生一条描述 |
| 分配区间 | 分配器 | 一个 arena 独占一个区间。各区间互不重叠，共同覆盖所属大块。对象不跨区间 |
| NUMA 放置区间 | 宿主指定策略，分配器执行 | BIND 的边界与分配区间对齐。INTERLEAVE 在大块内按字节粒度轮换节点，允许一个对象跨多个放置区间 |
| 原生大块 | 分配器 | 在创建时取得，持有到宿主确认可以销毁实例。各块地址可以不相邻 |
| `MemoryDesc` | 分配器生成，宿主传递 | 描述当前所有就绪大块，复制描述不延长原生资源的寿命 |
| 对象区间 | 分配器划分，宿主持有 | 一次申请位于一块连续内存内，原首地址用于归还 |

### 2.2 本模块职责

#### 原生资源获取与空间管理

`BufferAllocator` 位于缓存资源管理层。SDK、Worker 和独立应用用同一接口取得本地空间，按实际资源选择插件。深色节点标出本模块，实线表示直接调用，虚线表示描述依赖或规划中的协作。

```mermaid
flowchart TB
    H["SDK / Worker / 独立应用"]
    H -->|申请和归还| B["BufferAllocator"]
    H -->|登记和传输| T["TransferEngine"]
    H -.-> M["MemoryEngine · 规划"]
    T --> P["Platform / Transport"]
    M -.-> MB["MemoryBackend · 规划"]
    MB -.-> B
    B -->|生成| D["MemoryDesc"]
    T -.->|读取| D
    B --> L["PluginLoader"]
    T --> L
    B --> A["原生内存与 jemalloc"]
    H --> S["StorageAllocator"]
    style B fill:#153e68,stroke:#092747,color:#fff,stroke-width:3px
```

| 职责 | 执行时机 | 保证 |
| --- | --- | --- |
| 原生资源获取 | `Create` | 私有映射、共享映射、FabricMemory 或设备运行时提供原生大块。按宿主配置放置主机页，保留释放所需的上下文 |
| 池内空间管理 | `Allocate`、`Free` | 每个分配区间由一个专用 jemalloc arena 管理。一个对象只从一个区间取得连续空间，归还后复用原登记 |
| 资源描述 | `Describe` | 复制登记范围，不导出分配区间、arena 编号、传输权限或放置配置 |

单租户实例在创建时确定容量。即使两个相邻分配区间各剩 3 MiB，也无法合并交付一个 4 MiB 对象。所有候选均无法满足申请时返回 `nullptr`，由宿主决定是否淘汰或稍后重试。

### 2.3 协作方职责

| 事项 | 归属 | 交接条件 |
| --- | --- | --- |
| 选择内存来源、节点顺序和交错粒度 | SDK、Worker 或应用 | 根据部署拓扑构造 `extraArgs`，显式传给分配器。分配器只在建池时执行放置 |
| 内存类型、NUMA 与设备访问能力核验 | TE 及其后端 | 读取分配属性，在登记阶段核验。外部内存可直接走 TE 的范围列表入口 |
| 对象版本、对外授权、何时归还 | Worker 或应用 | 保持对象和大块有效，所有使用结束后交还原地址 |

[MemoryEngine](../memory_engine/README.md) 后续可协调跨节点内存访问，实际分配和回收仍由资源所在节点执行。

## 3. 典型使用场景（UseCase）

### 3.1 Worker 建池和复用对象

```mermaid
flowchart LR
    A["Worker"] -->|Create| B["BufferAllocator"]
    B -->|Describe 返回大块快照| A
    A -->|RegisterMemory| T["TE"]
    A -->|Allocate / Free| B
    B -->|每个分配区间一个 arena| J["jemalloc"]
    A -->|提交对象地址和长度| T
```

| 操作 | 成功后调用方得到什么 | 异常时如何处理 |
| --- | --- | --- |
| 创建与描述 | 一份覆盖全部大块的快照，可按块初始化后交给 TE | 创建失败不交付实例，登记失败不开放该池 |
| 对象申请 | 原首地址，配合申请时的长度提交读写 | 找不到连续区间时返回 `nullptr`，现有对象继续有效 |
| 对象归还与退出 | 对象空间由原池复用。更换 TE 时，已缓存对象可保留 | 注销忙时保留旧实例和整批资源。销毁分配器前须另行确认所有使用均已结束 |

### 3.2 SDK 通信池与 Worker 共享池

SDK 在四 NUMA 节点上使用 UB 时，保留整池一次登记的方式，同时希望连续的申请分散在四个节点。Worker 的共享池则要支持大对象跨越 NUMA 放置边界。两者向 TE 提交的都是一条连续地址描述，池内分配边界不同。

| 示例 | 映射与登记范围 | 分配区间 | 对象边界 |
| --- | --- | --- | --- |
| SDK，256 MiB 私有通信池 | 1 个匿名映射，1 条 Block | 4 × 64 MiB，各 1 个 arena | 按顺序轮换首选区间。单次申请不跨 64 MiB 分区 |
| Worker，16 GiB 共享池 | 1 个 memfd，1 个映射，1 条 Block | 整池 1 个 arena，按 1 GiB 交错放置 | 一个对象可以跨过 1 GiB 边界 |
| Worker，256 GiB FabricMemory | 16 个设备各 1 条 Block | 16 × 16 GiB，各 1 个 arena | 一个对象只使用一块的原生登记 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 需要什么 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker | 多设备建池 | 目标 1，准备大块并复用登记 | [FabricMem 多设备分配](#fabricmem-多设备分配) | IT1 |
| UC2 | Worker 或框架 | 对象读写 | 目标 3，传递子区间 | [分配与归还](#分配与归还) | IT2、IT4 |
| UC3 | 资源所有者 | 并发回收或退出 | 目标 4，保证旧访问结束 | [登记与回收](#登记与回收) | IT3 |
| UC4 | SDK | 四 NUMA 通信池 | 目标 1、3 | [主机内存布局](#主机内存布局) | IT5 |
| UC5 | Worker | 单映射共享池 | 目标 1、4 | [主机内存布局](#主机内存布局) | IT6 |
| UC6 | 框架或 Worker | 选择设备插件 | 目标 1、3 | [按类型装配](#按类型装配内存分配器) | IT4、IT7 |

## 4. 方案设计

### 4.1 类图

#### 公开接口与登记描述

[buffer_allocator.h](../api/include/datasystem/buffer_allocator.h) 和 [resource_desc.h](../api/include/datasystem/resource_desc.h) 定义应用可见的类型。`Create` 为静态工厂，析构为虚函数，另外三个方法为纯虚函数。图中的 `Type` 属于 `BufferAllocator`，其余嵌套类型属于 `MemoryDesc`。

```mermaid
classDiagram
    direction TB
    class BufferAllocator {
        +~BufferAllocator()
        +Create(Type type, uint64_t capacity, const std::string &extraArgs, std::unique_ptr~BufferAllocator~ &out) Status$
        +Describe() MemoryDesc const
        +Allocate(size_t size) void#42;
        +Free(void#42; addr) void
    }
    class Type {
        <<enumeration>>
        PRIVATE_MEMORY
        SHARED_MEMORY
        FABRIC_MEMORY
        DEVICE
    }
    class MemoryDesc {
        +std::vector~Block~ blocks
    }
    class Block {
        +void#42; addr
        +size_t size
        +Kind kind
        +std::optional~int32_t~ deviceId
        +std::optional~SharedMapping~ shm
    }
    class Kind {
        <<enumeration>>
        DRAM
        HBM
    }
    class SharedMapping {
        +int fd
        +uint64_t offset
    }
    BufferAllocator ..> Type : 选择
    BufferAllocator ..> MemoryDesc : 描述
    MemoryDesc *-- "1..*" Block
    Block --> Kind
    Block *-- "0..1" SharedMapping
```

#### 插件内部的所有权

[pool.h](../api/allocator/buffer/pool.h) 定义公共池实现，五个[具体类](../api/allocator/buffer/allocators.h)分别继承 `PooledAllocator`，各自只增加 `Status Initialize(uint64_t capacity, const std::string &extraArgs)`。图中以共享内存插件为例。`AddBlock` 消费原生资源所有权，只在初始化期间调用。

```mermaid
classDiagram
    direction TB
    BufferAllocator <|-- PooledAllocator
    class PooledAllocator {
        +~PooledAllocator()
        +Describe() MemoryDesc const
        +Allocate(size_t size) void#42;
        +Free(void#42; addr) void
        #PooledAllocator()
        #AddBlock(std::unique_ptr~NativeBlock~ block, size_t arenaCount, size_t alignmentBytes) Status
    }
    class ShmAllocator {
        +Initialize(uint64_t capacity, const std::string &extraArgs) Status
    }
    class NativeBlock {
        +~NativeBlock()
        +MemoryDesc::Block desc
    }
    class Arena {
        +Arena()
        +~Arena()
        +Initialize(void#42; addr, size_t size, MemoryDesc::Kind kind, size_t alignmentBytes) Status
        +Allocate(size_t size) void#42;
    }
    PooledAllocator <|-- ShmAllocator
    PooledAllocator *-- "1..*" NativeBlock
    PooledAllocator *-- "1..*" Arena
    Arena --> "1" NativeBlock : 借用子区间
    BufferAllocatorFactory ..> ShmAllocator : 构造并初始化
    ShmAllocator ..> HostOptions : 解析
```

| 类型 | 持有方和职责 | 释放条件 |
| --- | --- | --- |
| `BufferAllocatorFactory` | 主库通过加载器取得创建入口。`Construct` 在临时实例上调用具体类的 `Initialize` | 工厂可复用，无实例状态 |
| `HostOptions` | 主机插件解析的布局与页面参数，详见[初始化参数](#52-部署与初始化参数) | 只在创建时使用 |
| `PooledAllocator` | 具体实例持有按原顺序排列的 `blocks_`、按区间排列的 `arenas_` 和原子游标 `next_` | 宿主结束所有使用并注销后销毁实例 |
| `NativeBlock` | 具体插件在实现文件内派生资源所有者，持有映射、FD 或设备分配及必要的运行时引用。`desc` 仅借用这些资源 | 所有依赖该块的 arena 销毁后，按分配时的上下文释放一次 |
| `Arena` | 独占分配区间，持有稳定的回调上下文和预计算标志 | 先销毁 jemalloc arena，再销毁回调上下文 |

### 4.2 开发视图

```text
yuanrong-datasystem/
├── include/datasystem/             buffer_allocator.h、resource_desc.h
├── tests/ut/allocator/             接口、布局、失败回滚、分配复用
├── tests/st/allocator/             登记、跨进程与设备联调
├── transfer_engine/                登记、探测和传输
├── plugin/                         共用加载框架
└── allocator/
    ├── factory.h                   插件工厂
    └── buffer/
        ├── buffer_allocator.cpp    主库中的 Create 和设备候选识别
        ├── pool.h、pool.cpp        插件私有的分区、轮转和 jemalloc 回调
        ├── allocators.h            五个具体类的内部声明
        └── native/                 各插件的原生资源实现及导出入口
```

主库 `libtransfer_engine.so` 包含分配器入口和加载框架。CMake 与 Bazel 按下表从同一份源码生成插件和内置索引。每个插件独立编入池实现，私有链接带 `datasystem_` 前缀的 jemalloc 5.3.0 PIC 静态库并隐藏内部符号。JSON 解析使用 nlohmann_json。原生库只由对应插件依赖。参见[构建与打包约定](../transfer_engine/详细设计.md#94-cmake-与-bazel-构建约定)。

#### 按类型装配内存分配器

| `Type` | 具体类 | 实现名 | 插件文件 | 构建条件 |
| --- | --- | --- | --- | --- |
| `PRIVATE_MEMORY` | `PrivateMemoryAllocator` | `private` | `libbuffer_allocator_private.so` | 基础包 |
| `SHARED_MEMORY` | `ShmAllocator` | `shm` | `libbuffer_allocator_shm.so` | 基础包 |
| `FABRIC_MEMORY` | `FabricMemoryAllocator` | `fabric` | `libbuffer_allocator_fabric.so` | `BUILD_ASCEND` |
| `DEVICE`，Ascend | `AscendDeviceAllocator` | `ascend` | `libbuffer_allocator_ascend.so` | `BUILD_ASCEND` |
| `DEVICE`，CUDA | `CudaDeviceAllocator` | `cuda` | `libbuffer_allocator_cuda.so` | `BUILD_CUDA` |

1. `BufferAllocator::Create` 检查类型、容量和空出参。只有 `DEVICE` 需要判定进程可见的加速器平台。Linux 下按可见的编号设备节点（`/dev/davinciN`、`/dev/nvidiaN`，N 为十进制设备号）筛选候选，排除控制节点。并存两类设备返回 `K_INVALID`，无候选返回 `K_NOT_SUPPORTED`。同一平台可有多张卡。两套软件或插件可以同时安装。
2. 以实现名调用 `PluginLoader::Load(name, factory)`。工厂类型为 [BufferAllocatorFactory](../api/allocator/factory.h)，接口标识为 `datasystem.buffer_allocator/1`。首次加载前核验摘要。`shm` 与同名 Transport 由接口标识区分。选择不依赖 TE、Platform、传输开关或插件枚举顺序。
3. 调用 `factory.Create(capacity, extraArgs, out)`。选中的实现解析 JSON 并通过运行时核验逻辑设备号、驱动与访问条件。设备节点号不能替代运行时逻辑编号。未交付插件、缺少依赖或初始化失败时返回相应错误，不加载其他实现重试。

每个动态库在自己的实现文件中导出一次。以共享内存为例，导出宏使用[通用工厂契约](../plugin/详细设计.md#工厂签名与创建责任)。

```cpp
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "shm", ShmAllocator);
```

#### 单实例建池

```mermaid
flowchart TD
    A["BufferAllocator::Create"] --> B["PluginLoader::Load"]
    B --> C["BufferAllocatorFactory::Create"]
    C --> D["具体类 Initialize 校验配置"]
    D --> E["取得 NativeBlock 并完成放置"]
    E --> F["PooledAllocator::AddBlock 接管大块"]
    F --> G["按分配区间执行 Arena::Initialize"]
    G --> H{"全部大块就绪？"}
    H -->|否| E
    H -->|是| I["移动实例到 out"]
    D -.->|失败| X["临时实例逆序清理，out 保持为空"]
    E -.->|失败| X
    F -.->|失败| X
    G -.->|失败| X
```

`Initialize` 先验证完整布局，再逐块获取原生资源。`AddBlock` 接管一个原生大块并等分为指定数量的区间，按地址递增创建 arena。整个实例成功后才可调用 `Describe`。临时对象和正常实例共用析构路径，见[错误处理](#63-风险与诊断)。

### 4.3 关键交互

#### 主机内存布局

在四 NUMA 节点的鲲鹏 950 部署中，SDK 按芯片交错顺序选择节点，例如 `[0,2,1,3]`。分配器保留传入顺序。下图分别展示 SDK 和 Worker 的独立配置。

```mermaid
flowchart TB
    subgraph SDK["PRIVATE_MEMORY · 256 MiB · BIND"]
        A["1 个匿名映射 / 1 条 Block"] --> B["4 个 64 MiB 区间"]
        B --> C["arena 0 · 节点 0"]
        B --> D["arena 1 · 节点 2"]
        B --> E["arena 2 · 节点 1"]
        B --> F["arena 3 · 节点 3"]
    end
    subgraph Worker["SHARED_MEMORY · 16 GiB · INTERLEAVE"]
        G["1 个 memfd / 1 条 Block"] --> H["1 个 arena 覆盖整池"]
        H --> I["每 1 GiB 轮换节点 0、1、2、3"]
    end
    SDK ~~~ Worker
```

1. SDK 以 `PRIVATE_MEMORY` 申请匿名私有映射。BIND 按列表等分映射，创建四个互不重叠的分配区间。每次申请轮换首选 arena，分散通信内存访问负载。图中编号表示区间顺序，与 jemalloc 在进程中分配的编号独立。请求长度变化或空间不足时，各节点实际负载可以不同。
2. Worker 以 `SHARED_MEMORY` 创建一个 memfd，设置文件长度并建立一次 `MAP_SHARED` 映射。INTERLEAVE 在同一 arena 内按指定粒度依次放置各段，末段取剩余长度。节点数和交错段数均不增加 arena 数。SHM Transport 在首次建链时交换 FD。
3. 两种配置均在首次触页前按选定区间安装节点策略，显式绑定可逐段使用单节点 `MPOL_BIND`。任一区间设置失败即回滚。需要预触时，先完成全池放置，再执行可检查结果的预触。文件空间预留顺序见[页面策略](#页面与对齐)。
4. 宿主显式调用 `te.RegisterMemory(pool->Describe())`。TE 按需探测实际 NUMA 分布，只保留可靠信息。设置策略成功不保证页面已经驻留。一次登记可以产生多个后端句柄，登记条数不由 arena 数量决定。

#### FabricMem 多设备分配

##### 按设备创建独立大块

DataSystem 的 `HccsFabricMem` 模式依赖 ACL 设备上下文和 ADXL 进程级虚拟内存管理器。当前路径由 Worker 先调用 `te.Initialize()`，确保已启用 FabricMem 的 HIXL 后端完成初始化，再调用 `BufferAllocator::Create`。若 TE 只启用了其他后端，则仍缺少 FabricMem 的初始化条件，Worker 应在建池前报告配置错误。

该顺序仅约束依赖这条初始化路径的冷启动。私有内存和共享内存可以独立建池。运行时已由宿主准备好的设备内存也可直接创建。分配器不创建 HIXL 引擎，也不接收 TE、会话或注册句柄。

1. Worker 将 `shared_memory_size_mb` 换算为字节，按 `ascend_device_ids` 的原始顺序交付逻辑设备列表。列表非空、无重复，设备均可见。总容量必须是设备数乘以 1 GiB 的正整数倍，配置不合法时在分配前报错。
2. 每个设备取得一个等大的主机 DRAM 大块，记录原始逻辑设备。块数只由设备列表决定。各块的虚拟地址可以不相邻，多个设备也可以对应同一 NUMA 节点。
3. 每块绑定一个独立 arena。所有大块就绪后，Worker 保存 `Describe()` 快照，交给 TE 批量登记。

大块是登记和复用的单位。每次业务 `Allocate` 仍只交付一段连续的对象空间。

##### 批量登记与对象复用

```mermaid
sequenceDiagram
    participant W as Worker
    participant A as BufferAllocator
    participant T as TransferEngine
    participant H as HIXL Transport
    W->>T: Initialize 启用 HccsFabricMem
    T->>H: 准备设备上下文、运行时和引擎
    H-->>T: FabricMem 就绪
    T-->>W: 初始化完成
    W->>A: Create 传入总容量和有序设备列表
    A->>A: 每个设备取得一个大块并绑定一个 arena
    A-->>W: 返回已初始化的分配器
    W->>A: Describe 读取已就绪的大块信息
    A-->>W: 返回一个 MemoryDesc
    W->>T: RegisterMemory 传入 MemoryDesc
    loop 描述中的每个大块
        T->>H: 按分配设备和注册策略绑定引擎
    end
    T->>T: 核验所有大块是否满足后端要求
    T-->>W: 返回整批登记成功
    loop 申请并使用对象
        W->>A: Allocate 申请对象空间
        A-->>W: 返回对象首地址
        W->>W: 持有对象并确认可访问范围
        W->>T: TransferSync 使用对象地址和长度
        T-->>W: 返回本次传输结果
        opt 该对象已淘汰
            W->>W: 停止旧提交与重试，确认访问及引用结束
            W->>A: Free 传入原首地址
        end
    end
    Note over W,T: 更换 TE 时停止旧访问并排空，保留缓存对象
    W->>T: UnregisterMemory 传入原快照
    T-->>W: 确认整批注销成功
    W->>T: Finalize 旧实例
    Note over W,T: 新 TE 初始化后按原快照和权限重新登记
```

Worker 配置 16 个设备、总容量 256 GiB 时，分配器准备 16 个独立的 16 GiB 大块。下表给出默认仅向原分配设备注册时其中三块的使用方式。显式启用全量注册后，分配器仍交付相同的 16 块，HIXL Transport 负责[每块与全部引擎的绑定](../transfer_engine/HIXL详细设计.md#hccsfabricmem-的分块与引擎绑定)。

| 分配设备 | 原生内存 | HIXL 注册 | 池内对象示例 |
| --- | --- | --- | --- |
| 0 | 第 0 块，16 GiB | 引擎 0 | 对象 A 占 4 MiB，对象 B 占 8 MiB |
| 3 | 第 3 块，16 GiB | 引擎 3 | 对象 C 占 4 MiB |
| 15 | 第 15 块，16 GiB | 引擎 15 | 对象 D 占 2 MiB |

**登记。** 宿主调用一次 `te.RegisterMemory(allocator.Describe())`。TE 直接使用大块的类型、分配设备和已知映射信息，按需通过 `Platform` 获取主机 NUMA 分布等缺失信息。Transport 在注册时确认自身访问条件。每块至少有一个后端就绪才能发布。可选后端明确不支持时仅排除该路径。实际探测或原生注册出错时，TE 只撤销本批新增登记。宿主按整批状态处理。

- [SHM Transport](../transfer_engine/SHM详细设计.md#shm-建链与一次拷贝) 核验目标共享对象、完整映射、连续偏移和权限。首次选中该路径时由两端后端完成 FD 传递和映射，宿主无需处理建链。发起方可直接使用未登记的普通 DDR。
- `HccsFabricMem` 模式下，HIXL Transport 默认按分配器给出的原始逻辑设备注册。显式全量模式按配置绑定全部引擎。任何规定的绑定失败均使该批失败。TE 不从当前设备或 NUMA 节点推断归属。

**重建 TE。** Worker 保持分配器、大块、缓存对象和必要的运行时环境有效。按[登记与回收](#登记与回收)解除旧登记。新 TE 初始化后，Worker 用原快照和原权限重新登记。[HIXL Transport](../transfer_engine/HIXL详细设计.md#引擎与内存的归属) 在自己的引擎上取得新句柄。Worker 发布新实例的段描述。若访问方仍持有同一 `peer` 的有效引用，按[段刷新规则](../transfer_engine/SegmentManager详细设计.md#段引用的关闭与刷新)保留句柄，重新核验实例和授权，弃用旧连接与凭据。访问方 TE 重建、`peer` 改变或旧引用已关闭时才需重新打开段。

**对象分配。** Worker 调用 `Allocate` 取得对象地址。TE 按地址找到覆盖请求的登记，HIXL 复用对应引擎和句柄。TE 和 Transport 均不读取 arena 编号或分配器内部状态。

**登记失败。** 例如第 4 块注册失败，Worker 不开放该池。TE 逆序撤销本批新增登记，完成后返回原错误。若返回 `K_ROLLBACK_INCOMPLETE`，Worker 保留 TE、原池和完整快照，按[登记与回收](#登记与回收)继续注销。普通登记失败或重复登记错误不得触发对已有批次的注销。

#### 调用方复用已登记的收发区

以下示例中 `pool` 是 SDK 持有的空成员，`te` 已初始化。一次调用创建四个分配区间，登记一段连续地址。SDK 在同一实例中复用该池，不在每次读写前重复执行。

```cpp
/**
 * @brief Prepare a private communication pool on four host NUMA nodes.
 * @param[in,out] te Initialized SDK engine that registers the entire mapping.
 * @param[out] pool Empty owner. Retain the created pool even if registration needs cleanup.
 * @return Creation or registration status. Resume incomplete rollback with the full snapshot.
 */
Status PrepareSdkPool(TransferEngine &te, std::unique_ptr<BufferAllocator> &pool)
{
    constexpr uint64_t CAPACITY = 256ULL << 20;
    const std::string args = R"({"numaPolicy":"BIND","numaNodes":[0,2,1,3]})";
    Status rc = BufferAllocator::Create(BufferAllocator::Type::PRIVATE_MEMORY, CAPACITY, args, pool);
    if (!rc.IsOk()) {
        return rc;
    }
    return te.RegisterMemory(pool->Describe());
}
```

当 UB 显式采用按对象登记时，宿主仅对有效对象范围调用 `RegisterMemory(ranges)`，结束访问后按原范围注销。该模式与上例的整池登记互斥，不能对重叠范围重复登记。大对象超过单区间上限时，由 SDK 按业务流程决定是否分批申请和传输。

整池登记成功后，宿主按请求申请区间。写入时由调用方按需拷入数据并提交该区间的首地址。读取时由调用方在传输成功后取用或拷出数据。确认相关访问和业务使用都已结束，才可归还区间。销毁底层大块前须先注销登记。详见[发起方缓冲的登记要求](../transfer_engine/SegmentManager详细设计.md#发起方缓冲的登记要求)。

#### 分配与归还

##### 每个分配区间独占一个 arena

`PooledAllocator::AddBlock` 接管大块后，将 `[addr, addr + size)` 划为 N 个等长区间。第 i 段的起点为 `addr + i × (size / N)`。`Arena::Initialize` 只接收本段的首地址、长度、介质和对象对齐。区间与大块首尾对齐，互不重叠，不跨块。`Describe` 仍只复制一条 `NativeBlock::desc`。

1. 通过 `arenas.create` 使用默认回调建立 arena，管理元数据留在主机。在第一次申请前安装 `arena.<i>.extent_hooks`。`Arena::Hooks` 及回调表的地址保持稳定，保存 arena 编号、区间边界、介质、原子取页游标和预热标志，销毁前始终有效。
2. 申请新 extent 时检查地址、长度、对齐、加法溢出和区间尾界。仅在指定地址与下一个可用位置匹配时满足定址申请，原子比较交换推进游标。无法满足时返回空，禁止回退到区间外。游标只记录已交给 jemalloc 的范围，不随对象归还回退。
3. jemalloc 在同一区间内切分和合并相邻空闲 extent。归还时保留底层映射与登记，拒绝会解除映射或打洞的回收。销毁回调不单独释放所借页，最后由原生所有者释放整块。页面操作按介质区分，`zero` 和 `commit` 仅反映实际保证。

**回调约束。** `alloc` 只借用所属分区的页。`dalloc` 返回 `true` 让 jemalloc 保留地址，`destroy` 不归还原生大块。`split` 和 `merge` 仅允许本区间内合法的切分和相邻合并。拒绝对固定映射的 `decommit`、`purge_lazy` 和 `purge_forced`。正常 `commit` 仅确认已有可访问范围，不重新分配页。对 HBM 禁止主机写入，无法满足显式清零要求时拒绝该请求。

**初始化预热。** 沿用 DataSystem 的 `FakeAllocate` 方式。逐个 arena 选择分区内可用的最大 size class，置预热标志，允许首次取页并置 `commit=false`，后续取页返回空。预热期间提交回调拒绝提交（返回 `true`），使 jemalloc 有机会先接管连续区间。预期结果为空指针，不能将它判定为业务 OOM。意外取得指针时记录并立即归还。所有分支退出时清除预热标志，正常申请可复用该范围。此步骤不等同于 `populate`，不得以预热代替页面预触或后端登记。

**设备内存。** 沿用 DataSystem 的 `DEV_DEVICE` 和 `FlexibleMmap` 对接方式。设备运行时通过 `aclrtMalloc` 或 `cudaMalloc` 等接口取得真实 HBM。回调交付这段设备地址空间中的页，`Allocate` 直接返回设备指针。主机只管理分配元数据，无需建立同尺寸主机映射或转换地址。设备内存回调不得调用主机页提交、回收或清零操作，也不得开启 CPU 对载荷的调试填充。销毁时，在对应的设备上下文中释放大块，再解除对运行时的依赖。

##### 单区间分配与多区间轮转

初始化时按 arena 预计算 `MALLOCX_ARENA(id) | MALLOCX_TCACHE_NONE | MALLOCX_ALIGN(alignment)`。禁用线程缓存，避免从其他 arena 的缓存取出对象。

```mermaid
flowchart TD
    A["PooledAllocator::Allocate(size)"] --> B{"size 为 0？"}
    B -->|是| Z["返回 nullptr"]
    B -->|否| C{"arenas_ 仅 1 项？"}
    C -->|是| D["选择唯一 arena"]
    C -->|否| E["next_ 原子递增并取模"]
    D --> F["Arena::Allocate 调用 datasystem_mallocx"]
    E --> F
    F -->|成功| G["返回原首地址"]
    F -->|失败| H{"还有未尝试的 arena？"}
    H -->|是| I["按顺序选择下一项"]
    I --> F
    H -->|否| Z
```

- `Allocate(0)` 返回 `nullptr`。单 arena 直接调用一次 `datasystem_mallocx(size, flags)`，不访问轮转游标。
- 多 arena 以 `N = arenas_.size()` 为准。用 `ticket = next_.fetch_add(1, std::memory_order_relaxed)` 取得首选序号，起点为 `ticket % N`。首选失败才按顺序轮转，最多尝试 N 次。第 k 次改选成功时，若游标仍为 `ticket + 1`，尝试一次 relaxed CAS 调整到 `ticket + k + 1`，不覆盖其他线程已推进的游标。首选成功不做 CAS。无须估算空闲量或查询对象大小。
- `Free(nullptr)` 直接返回。其余调用以原首地址执行 `datasystem_dallocx(addr, MALLOCX_TCACHE_NONE)`。允许跨线程归还，申请与归还必须使用同一份 jemalloc 运行库。jemalloc 根据自身元数据完成定位和回收。

分配与归还无需逐笔查询实际大小、探测 NUMA 或调用 TE。归还时无需遍历大块。封装层不维护第二份逐对象索引，不加整池锁。jemalloc 内部负责并发分配和归还的同步。

#### 登记与回收

对于框架已有的 DDR 或 HBM，应用用 `std::vector<std::pair<void *, size_t>>` 收集各范围的首地址和字节数，调用 `te.RegisterMemory(ranges)`。注销时传入同一批范围。

两种登记方式均可省略第二个参数 `mode`，默认允许对端读写。宿主可传入 `Permission::RDONLY` 或 `Permission::WRONLY` 限定方向。同一批次共用一个模式。TE 将 `mode` 原样传给 `RegisterBuffer`，作为对端权限上限。该上限不改变本地访问能力，也不写入 `MemoryDesc`。TE 在[打开段时](../transfer_engine/SegmentManager详细设计.md#发布与授权)确认对端的实际权限。[TE 登记流程](../transfer_engine/SegmentManager详细设计.md#登记和注销已有内存)与 [HIXL 接入](../transfer_engine/HIXL详细设计.md)分别定义通用登记和后端注册条件。

| 操作 | 宿主须确认的条件 | 结果 |
| --- | --- | --- |
| 归还单个对象 | 停止该对象的旧提交和重试，确认排队任务、在途访问及业务引用均已结束 | 用原首地址调用 `Free`。大块登记和其他对象保持有效 |
| 继续清理未发布的登记 | 仅在 `RegisterMemory` 返回 `K_ROLLBACK_INCOMPLETE` 时，以原完整输入调用 `UnregisterMemory` | `K_NOT_READY` 时继续保活并重试。`K_OK` 解除本批保活要求，不影响其他批次 |
| 解除一个 TE 的登记 | 停止该实例对相关范围的新访问，撤回旧授权并排空相关使用。以原快照调用 `te.UnregisterMemory(desc)` | 成功后只解除该批登记。其他 TE 的登记及池中对象可保留。返回 `K_NOT_READY` 时保留旧实例和整批资源，排空后原样重试，成功后再退出旧实例 |
| 销毁分配器 | 停止新申请，全部对象已归还，各 TE 均已注销，相关映射视图及设备访问均已结束 | 销毁 arena，释放回调上下文、原生大块及运行时引用 |

`Wait` 返回 `K_PENDING` 时不会取消传输。`Wait(batchId, requestIds[i])` 返回单项终态只说明这一项已结束访问。`Finalize()` 返回也不能代替注销成功的确认。SDK 和 Worker 按[DataSystem 的 Set/Get 流程](../transfer_engine/详细设计.md#sdk-与-worker-接入示例)管理旧请求和同址复用。

### 4.4 模块依赖图

```mermaid
flowchart TB
    W["宿主"] --> A["BufferAllocator"]
    W --> T["TE"]
    A --> D["MemoryDesc"]
    T --> D
    A -->|按类型获取工厂| L["共用 PluginLoader"]
    L -.-> I["内存分配器实现"]
    I --> M["共享映射或设备运行时"]
    I --> J["jemalloc 专用 arena"]
```

分配器记录分配时的上下文，TE 核验并登记。双方只共享描述定义，TE 重建不要求重新分配大块。

### 4.5 关键数据结构

#### MemoryDesc 与大块初始化

`MemoryDesc` 是分配器与 TE 共用的公开值类型。`Describe()` 按值返回所有就绪大块的快照。宿主可直接调用 `te.RegisterMemory(memory.Describe())`，也可在登记前遍历 `blocks` 初始化对应内存。读取描述不触发原生内存分配、设备探测或后端注册。

以下 C++17 类型定义放在双方共用的头文件中，位于 `datasystem::v2` 命名空间。

```cpp
/**
 * @brief Describe all native blocks in one allocator registration without transferring ownership.
 */
struct MemoryDesc {
    /** @brief Identify the memory medium independently of the allocator or transport. */
    enum class Kind { DRAM, HBM };

    /**
     * @brief Identify the backing object and offset of a local shared-memory mapping.
     */
    struct SharedMapping {
        int fd;           /**< Borrowed descriptor in the allocating process. */
        uint64_t offset;  /**< Byte offset of addr in the shared object. */
    };

    /**
     * @brief Describe a single contiguous memory range and its known placement.
     */
    struct Block {
        void *addr;       /**< Base address of the native block. */
        size_t size;      /**< Contiguous byte count starting at addr. */
        Kind kind;        /**< Physical memory type. */
        std::optional<int32_t> deviceId = std::nullopt;  /**< Runtime-local allocation device, if known. */
        std::optional<SharedMapping> shm = std::nullopt; /**< Shared mapping, if available. */
    };

    std::vector<Block> blocks;  /**< One entry per registration range, independent of arena count. */
};
```

每个大块必须有非空的 `addr`、正数 `size` 和明确的 `kind`。首版按以下规则填写已知属性。

| 内存来源 | `kind` | `deviceId` | `shm` |
| --- | --- | --- | --- |
| `PRIVATE_MEMORY` | `DRAM` | 留空 | 留空。整池仅一条 Block |
| `SHARED_MEMORY` | `DRAM` | 留空 | 本进程借用的 memfd 和映射偏移 0，整池仅一条 Block |
| Ascend FabricMemory | `DRAM` | 原始分配设备 | 仅在另有可核验的共享映射时填写 |
| 设备内存 | `HBM` | 所属设备 | 留空 |

`deviceId` 由分配方按分配时的运行时上下文填写。`DEVICE` 使用本进程唯一的加速器平台解释该编号。远端设备编号不用于选择本地运行时。TE 直接使用该值，无需反查分配器或重复探测。`shm.fd` 仅表示本进程内可用于共享数据的映射，纯记账 FD 不填。分配方须保持 FD、原映射及范围有效，直到相关登记解除。快照副本不拥有 FD。跨进程传递由 SHM Transport 负责。

快照只复制元数据。宿主可以读取字段，登记和注销须使用原描述或同一批大块的等价副本，不改写分配属性。描述中不含对象索引、池内分配状态、设备注册句柄和协议可用性。

#### 状态与并发

| 资源 | 分配器维护的信息 | 并发时必须保证的行为 |
| --- | --- | --- |
| 原生大块 | 基址、容量、介质、创建上下文和释放依据 | 固定布局下只交付全部就绪的大块，宿主保证销毁不与读取描述或登记并发 |
| 池内分配 | 每个分配区间的 arena、分配标志、取页游标和回调上下文。jemalloc 维护对象占用 | 同时在用的对象不重叠。多区间共用实例内的原子轮转位置。允许在另一线程归还 |
| 传输登记 | TE 持有后端登记，分配器保留原生大块 | 对象归还不触发注销，注销完成不代替对象归还 |

实例交付后，`Describe`、`Allocate` 和 `Free` 支持并发。`Describe` 只读不可变的大块描述，不读取分配游标。析构与所有操作互斥，由宿主保证。申请失败不改变已交付对象的地址或内容。回收使用原首地址，与最后一次传输的偏移和长度无关。进程重启后旧虚拟地址失效。

### 4.6 组件接口设计

| 交互 | 输入 | 输出和失败处理 |
| --- | --- | --- |
| `BufferAllocator::Create` → `PluginLoader::Load` | 分配器接口与实现名 | 返回已校验的工厂，未选实现不加载 |
| `BufferAllocatorFactory::Create` → `Initialize` | 总容量、JSON 配置 | 校验布局后初始化。中途失败清理本批已取得的原生资源 |
| `Initialize` → `AddBlock` → `Arena::Initialize` | 已就绪的大块范围与释放上下文 | 空间管理仅在已交付范围内分配，底层释放由取得资源的实现完成 |
| 实现 → 宿主 → TE | `Describe()` 返回的 `MemoryDesc` | 宿主传入整批描述，TE 按块核验，分配器不调用后端注册接口 |

内部声明见 [pool.h](../api/allocator/buffer/pool.h) 和 [allocators.h](../api/allocator/buffer/allocators.h)。以下为共享内存插件在 `Initialize` 中完成所有权移交时调用的接口。其余插件复用相同的分区和释放契约。

```cpp
Status AddBlock(std::unique_ptr<NativeBlock> block, size_t arenaCount, size_t alignmentBytes);
```

`block` 按值转移，调用者通过 `std::move` 交出原生资源。`arenaCount` 和 `alignmentBytes` 是已校验的输入。成功返回 `K_OK`。失败时工厂销毁整个临时实例，不能以减少分区数或降低容量的方式交付。

## 5. 对外接口

### 5.1 调用接口

| 接口 | 调用方 | 频率 | 结果 |
| --- | --- | --- | --- |
| `Create`、`Describe` | 宿主 | 建池与登记时 | 已初始化实例、按值返回的描述 |
| `Allocate`、`Free` | 资源所有者 | 每次对象申请与归还 | 首地址或 `nullptr`，归还无返回值 |

宿主通过 `BufferAllocator::Create(type, capacity, extraArgs, out)` 创建实例。工厂按 `type` 选择具体子类。该实现解析 JSON 字符串，核验容量、设备和布局约束，完成初始化后通过基类接口交付实例。业务只需调用 `Allocate` 和 `Free`，不依赖子类或池的组织方式。

#### BufferAllocator 接口

```cpp
/**
 * @brief Manage local memory blocks. The caller keeps allocations alive through the last access.
 */
class BufferAllocator {
public:
    /** @brief Choose the native source of memory for this allocator. */
    enum class Type {
        PRIVATE_MEMORY, /**< Private host memory, optionally partitioned across NUMA nodes. */
        SHARED_MEMORY,  /**< One shared host mapping backed by a single memfd. */
        FABRIC_MEMORY,  /**< Ascend-affine host memory, one block per allocation device. */
        DEVICE          /**< Device memory on the sole detected accelerator platform. */
    };

    /**
     * @brief Destroy the allocator after all allocations and registrations have been released.
     */
    virtual ~BufferAllocator() = default;

    /**
     * @brief Create and initialize an allocator for local memory.
     * @param[in] type Native memory source. DEVICE requires exactly one detected platform.
     *                 Multiple devices on the same platform are supported.
     * @param[in] capacity Positive total capacity in bytes.
     * @param[in] extraArgs JSON object string parsed once by the selected implementation.
     * @param[out] out Empty owner receiving the initialized allocator on success.
     * @return K_OK on success, K_INVALID for invalid configuration or ambiguous devices,
     *         K_NOT_SUPPORTED if no accelerator is detected for DEVICE, or the setup error.
     *         On failure an initially empty out remains empty.
     */
    static Status Create(Type type, uint64_t capacity, const std::string &extraArgs,
                         std::unique_ptr<BufferAllocator> &out);

    /**
     * @brief Describe the initialized native blocks without allocating object space.
     * @return A snapshot of all initialized blocks and their known attributes.
     */
    virtual MemoryDesc Describe() const = 0;

    /**
     * @brief Allocate one contiguous range within a single arena.
     * @param[in] size Positive number of requested bytes.
     * @return The allocation base, or nullptr for zero size or insufficient contiguous space.
     */
    virtual void *Allocate(size_t size) = 0;

    /**
     * @brief Return a live allocation to the issuing allocator.
     * @param[in] addr Original allocation base. A null pointer is a no-op.
     * @pre All uses have ended. Return each allocation exactly once.
     */
    virtual void Free(void *addr) = 0;
};
```

`Create` 报告配置、运行时和原生资源初始化错误。`Allocate` 只在已就绪的大块内寻找空间。零长度返回 `nullptr`。对正长度申请，`nullptr` 表示当前无法提供所需的连续区间。成功时返回的指针属于原地址域，HBM 地址须通过相应的设备访问机制使用。

宿主保留申请首地址和长度，即使传输只使用其中一个子区间，归还时仍传入原首地址。`Free(nullptr)` 不执行操作。调用方负责排空所有访问，禁止交回内部地址、跨实例归还或重复归还。同址复用后，指针值无法区分前后两次分配。归还对象不撤销大块登记。

#### 按块初始化并登记

下面的示例在 Worker 初始化时在大块就绪后按块建立映射索引。它使用已创建的 `BufferAllocator` 实例，`InitAndRegister` 是宿主侧辅助函数。回调只在初始化阶段运行，返回 `Status`。某一块初始化失败时，宿主清理已完成的初始化工作，整批不登记。应用须在登记前完成所需的设备同步。遍历大块不授予覆盖池内元数据或在用对象的权限。

```cpp
/**
 * @brief Prepare each native block before registering the full snapshot.
 * @param[in,out] te Initialized engine that will own the registration.
 * @param[in] memory Allocator holding the native blocks.
 * @param[in] initBlock Host callback invoked once per block until an error occurs.
 * @return The first preparation error or the batch registration status.
 */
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

`type` 和 `capacity` 只通过工厂参数传入。`extraArgs` 须为 JSON 对象，所选插件解析一次。字段名和枚举值区分大小写。零容量、无效类型、未知字段、互斥项、整数越界或非法布局返回 `K_INVALID`。涉及长度、地址、乘法及对齐的运算先检查溢出和 `size_t` 可表示范围。配置校验在取得原生资源之前完成。

| `Type` | `extraArgs` 示例 | 登记范围和分配区间 |
| --- | --- | --- |
| `PRIVATE_MEMORY` | `{}` 或 `{"arenaCount":4}` | 一个私有映射，默认一个 arena，指定数量时等分。由 OS 决定放置 |
| `PRIVATE_MEMORY` | `{"numaPolicy":"BIND","numaNodes":[0,2,1,3]}` | 一个映射，四个区间依次绑定节点，各一个 arena |
| `SHARED_MEMORY` | `{"numaPolicy":"INTERLEAVE","numaNodes":[0,1,2,3],"interleaveBytes":1073741824}` | 一个 memfd、一个共享映射、一个 arena。每 1 GiB 轮换节点 |
| `SHARED_MEMORY` | `{"fallocate":true}` | 容器部署可显式预留共享文件空间 |
| `FABRIC_MEMORY` | `{"deviceId":3}` 或 `{"deviceIds":[3,11]}` | 两种写法互斥。按有序设备列表等分，每设备一块、一个 arena。每块为 1 GiB 的正整数倍 |
| `DEVICE` | `{"deviceId":0}` | 单个可见逻辑设备，一块设备内存、一个 arena。平台由创建入口判定 |

#### 主机内存参数

`PRIVATE_MEMORY` 和 `SHARED_MEMORY` 共用 `HostOptions`。JSON 解析时保留字段是否显式提供的信息，先检查组合再填默认值。分配区间长度必须为正数，等分后满足页粒度。页粒度取系统页及 jemalloc 支持的页对齐要求，显式大页还须按对应大页对齐。宿主需要调整预算时在创建前完成，分配器不隐式增大总容量。

| `numaPolicy` | `numaNodes` | `arenaCount` | `interleaveBytes` |
| --- | --- | --- | --- |
| 省略且无节点 | 不提供 | 正整数，默认 1 | 不提供 |
| `BIND` | 非空有序节点列表，允许重复，列表长度决定 arena 数 | 不得同时指定 | 不提供 |
| `INTERLEAVE` | 非空有序节点列表，按顺序循环 | 正整数，默认 1，与节点数无关 | 必填，正数且按所选页粒度对齐 |

`numaPolicy` 仅接受 `BIND` 或 `INTERLEAVE`。未指定策略且提供 `numaNodes` 时按 BIND 解释。内部 `NumaPolicy::DEFAULT` 表示未指定放置。节点编号为进程允许使用的非负整数。重复节点如 `[0,1,0,1]` 在 BIND 下仍对应四个互不相交的分配区间。INTERLEAVE 从映射首地址开始轮换，不在 arena 边界重新计数。共享池固定一个 arena，拒绝 `arenaCount > 1` 和长度不为 1 的 BIND 列表。Worker 不向共享池透传多 arena 配置。

#### 页面与对齐

| 字段 | 作用范围 | 默认与约束 |
| --- | --- | --- |
| `pagePolicy` | 两类主机映射 | `DEFAULT` 沿用系统页策略。`THP` 申请透明大页提示，不承诺全部驻留大页。`HUGETLB` 使用显式大页，容量和区间边界均须对齐对应大页 |
| `populate` | 两类主机映射 | 布尔值，默认 `false`。为真时完成 NUMA 放置后预触全部页面，检查结果 |
| `fallocate` | 仅共享池 | 布尔值，默认 `false`。为真时对指定长度的 memfd 执行空间预留。沿用 Worker 校验，不能同时开启 `populate` |
| `alignmentBytes` | 主机映射和 FabricMemory | 默认 64，取 1～4096 的 2 次幂，仅约束对象首地址。设备内存按选定运行时要求对齐 |

共享文件先定长，映射后先安装放置策略，再执行会分配页面的操作。显式预留、页面策略或预触失败均返回对应错误并回滚。`populate=false` 只关闭分配器主动预触，显式预留或后端锁页仍可能使页驻留。对象归还不对共享文件打洞。

设备编号须为运行时可接受的非负 `int32_t`。FabricMemory 的设备列表非空、不可重复。`DEVICE` 仅接受 `deviceId`。设备运行时分配的范围须满足 jemalloc 对区间首址和长度的页对齐要求，不能将池外地址纳入登记。`capacity` 是池总字节预算，大小分级、对齐和碎片会影响单次最大可分配长度。

### 5.3 环境变量

公共接口不新增环境变量。宿主在创建时传递配置，设备上下文由相应实现核验。

## 6. 约束与风险

### 6.1 约束

| 序号 | 约束 | 违规后果 | 责任方 |
| --- | --- | --- | --- |
| 1 | 一次对象申请不跨分配区间 | 不能按原指针交还给唯一的 arena | 分配器 |
| 2 | 记录实际分配设备，不能用登记线程所在设备替代 | 选错引擎或注册失败 | 分配器记录，TE 核验 |
| 3 | 先结束所有使用，再用原地址归还一次 | 新对象被迟到访问覆盖，或重复归还 | 宿主 |

### 6.2 性能与资源上限

**性能目标。** 按设备分块为并发请求提供多个可独立执行传输的引擎，避免所有对象集中在单个引擎上。在 [16 个设备均分 256 GiB](#fabricmem-多设备分配)且仅在原分配设备注册的配置中，Worker 调用一次 `RegisterMemory`，TE 建立 16 条大块登记，HIXL 完成 16 次原生注册。对象复用不增加注册次数。一次对象传输只使用所属块的注册，单个对象的带宽不会自动叠加多个引擎的带宽。

**分配开销。** 每个 arena 保存固定大小的回调上下文和分配标志。单区间申请和非空归还各调用一次 jemalloc，多区间申请最坏尝试全部区间一次。分配和归还均在对象读写关键路径上，不能增加整池锁、逐对象索引、插件查找或 NUMA 查询。

### 6.3 风险与诊断

| 场景 | 结果与诊断 |
| --- | --- |
| 创建失败 | 临时实例按依赖逆序清理已取得的资源，返回首次初始化错误，空 `out` 保持为空。记录插件、阶段、失败分区或设备。显式放置失败不降级 |
| 分配返回 `nullptr` | 检查长度、分配区间大小、对齐和碎片。其他对象和登记保持有效 |
| TE 登记失败 | Worker 区分已回滚与 `K_ROLLBACK_INCOMPLETE`。完整输入保活及重试由[登记与回收](#登记与回收)规定 |
| 析构 | 依次销毁 arena、回调、原生资源和运行时引用。对有错误返回的底层操作按其契约处理并记录，保持所依赖的回调在 arena 生命周期内有效。析构不抛异常 |

归还对象和销毁实例分别遵循 `Free` 与析构契约。插件无后台释放任务。

## 7. 落地步骤

| 阶段 | 交付内容 | 完成判据 |
| --- | --- | --- |
| 基础分配 | 固定大块布局、工厂、描述和指针接口 | 非法配置、碎片、并发分配与回收测试通过 |
| TE 联调 | 在 TE P0 主机路径验证批量登记、读写和退出 | 对象复用不触发重复登记，注销忙时保留大块 |
| 多设备 | 配合 TE P1 验证 FabricMem 与 HIXL | 注册次数、设备归属和异常回滚符合预期 |

## 8. 测试方案

[声明编译检查](../api/tests/ut/allocator/buffer_allocator_api_test.cpp)覆盖四种类型和五个工厂导出。以下为实现阶段的测试落点。

| 路径 | 覆盖范围 |
| --- | --- |
| `tests/ut/allocator/buffer_allocator_test.cpp` | 参数校验、创建与回滚、插件选择、Describe |
| `tests/ut/allocator/arena_test.cpp` | 取页、预热、对齐、轮转、跨线程归还和碎片 |
| `tests/st/allocator/registration_test.cpp` | IT1～IT4，整批登记、故障恢复和设备读写 |
| `tests/st/allocator/host_memory_test.cpp` | IT5～IT6，四 NUMA 与跨进程 SHM |
| `tests/st/allocator/device_plugin_test.cpp` | IT7，插件加载与单平台约束 |

### 8.1 单元测试

- 独立创建两个 `ShmAllocator` 实例，验证工厂复用、实例互不影响，未加载同名 SHM Transport。注入第 N 块获取、arena 创建和回调安装失败，验证逆序清理、空出参和原始错误。
- 验证零容量、容量换算溢出、错误 JSON、设备列表为空或重复、单复数配置同时出现时不会交付实例。
- 验证零长度、空指针、对齐、指定地址及块尾边界。单区间不触发轮转，首选成功不访问后续块，恰好够用时仍尝试。构造两个区间各余 3 MiB，申请 4 MiB 时返回 `nullptr`，不得从池外分配。
- 多线程交错申请和跨线程归还，检查活跃范围不重叠且均在所属块内。释放大量小对象后再次申请大对象，验证页复用、碎片影响及游标边界。
- 注入第 3 个分区绑定失败，核验前序资源释放、原始错误与空出参。覆盖重复节点、非法节点、BIND 与 arenaCount 冲突、共享池多区间、预留与预触互斥、大页未对齐、预触失败。
- 验证预热返回空后标志复位、意外成功时只归还一次。验证多线程改选时游标不覆盖新进度，同一分区内的相邻空闲范围可再次服务大请求。
- 分别注入普通登记失败、重复登记和回滚未完成。仅最后一种用完整原输入继续注销，先返回 `K_NOT_READY` 再成功。未完成期间禁止重用范围，旧批次不受影响。

### 8.2 集成与系统测试

| 测试 | 用例与目标 | 验证方法和断言 |
| --- | --- | --- |
| IT1 | UC1，目标 1 | 在 16 个设备上申请 256 GiB，检查 `Describe()` 返回的单份描述覆盖 16 块内存，每块 16 GiB、设备归属正确、地址范围互不重叠。对不等分或不满足对齐的容量，确认未发生原生分配。设备 3 分配、设备 7 的线程登记时，默认只在设备 3 对应的引擎上注册。再显式启用全量注册，检查大块和引擎数量均不变。两次建池的原生注册次数分别为 16 和 256，反复申请和归还 4 MiB 对象不增加注册次数。 |
| IT2 | UC2，目标 3 | 交错访问不同块的对象，核对每个对象使用的引擎、范围、数据内容和完成状态。拒绝跨块请求，内部地址不能用于注销。 |
| IT3 | UC3，目标 4 | 注入部分分配失败、HIXL 绑定失败、可选后端原生注册错误、批内单块注销忙和迟到完成。验证登记失败整批回滚、注销忙时保留整批并可重试。不得提前释放或重复归还。同一块由两个实例登记时，两份登记均结束后才能释放。 |
| IT4 | UC2、UC6，目标 1、3 | 在设备上分配 HBM，检查结果直接位于原始设备区间，执行设备写入和读回。反复分配、归还、销毁，检查无 CPU 对载荷的访问、无额外主机镜像、无运行时资源泄漏。 |
| IT5 | UC4，目标 1、3 | 四节点 SDK 按 0、2、1、3 建立四个等长分区。检查放置调用和实际分布，首选均成功时按顺序轮转。整池只交付一条 Block，大于单区间的申请失败 |
| IT6 | UC5，目标 1、4 | 单 memfd 在 1 GiB 粒度交错放置。验证一次描述、跨交错边界的大对象申请、SHM 传递 FD 和一次拷贝。覆盖开启 fallocate 的容器环境 |
| IT7 | UC6，目标 1、3 | 分别模拟无设备、双平台、单平台多卡、缺插件与不可见编号。双平台拒绝创建，单平台只加载对应插件。主机池不依赖设备插件 |

### 8.3 性能与恢复验证

- 固定请求大小、对齐、并发度和缓存设置，对照直接调用同一 jemalloc 的基线，比较单 arena、多 arena 首选命中、轮转改选和跨线程归还的吞吐与时延。另行统计初始化成本。Worker 对照原配置验证预触耗时、吞吐、尾时延、大对象成功率、FD 和登记数。UB 集成按 kvtest 比较端到端平均时延、P99、P99.99 和最大时延。
- 固定总容量、请求大小和并发度，对比单设备与多设备的吞吐、P99 时延、各引擎负载分布、初始化时间和稳态注册次数，核实多设备带来的实际收益。

- 验证当前 `HccsFabricMem` 冷启动时先准备 HIXL 运行时。保留对象重建 TE，注入一次注销忙，确认旧实例仍在，注销成功后再退出。检查新登记可访问原地址及内容，旧句柄不再生效。
