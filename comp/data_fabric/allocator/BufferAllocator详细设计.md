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
| 原生大块 | 分配器 | 在创建时取得，持有到宿主确认可以销毁实例。各块地址可以不相邻 |
| `MemoryDesc` | 分配器生成，宿主传递 | 描述当前所有就绪大块，复制描述不延长原生资源的寿命 |
| 对象区间 | 分配器划分，宿主持有 | 一次申请位于一块连续内存内，原首地址用于归还 |

### 2.2 本模块职责

#### 原生资源获取与空间管理

`BufferAllocator` 的实现分开处理两个问题。

| 内部职责 | 处理内容 | 变化示例 |
| --- | --- | --- |
| 原生资源获取 | 在正确的运行时上下文中申请、映射和释放资源，保留对称释放所需的信息 | SHM 使用共享映射，FabricMemory 在相应设备上下文中申请主机内存，HBM 由设备运行时分配 |
| 池内空间管理 | 每个原生大块绑定一个专用 jemalloc arena，由 jemalloc 切分、复用和回收对象空间 | SHM、FabricMemory 和 HBM 共享同一套分配与归还流程 |

`Free` 归还的是本次申请对应的区间。池内对象归还后，底层大块仍可用于其他对象，原有的 TE 登记继续有效。TE 负责探测 NUMA 分布、验证可用传输后端，分配策略无需维护传输拓扑。

一个实例管理固定总容量，同一范围只有一个分配方。每次申请必须落在一个大块内。两个大块各剩 3 MiB 的连续空间时，无法交付一段 4 MiB 的内存。所有候选块都无法满足申请时返回 `nullptr`，宿主决定是否淘汰对象或稍后重试。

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
    A["Worker"] -->|Create| B["BufferAllocator"]
    B -->|Describe 返回大块快照| A
    A -->|RegisterMemory| T["TE"]
    A -->|Allocate / Free| B
    B -->|每块一个 arena| J["jemalloc"]
    A -->|提交对象地址和长度| T
```

| 操作 | 成功后调用方得到什么 | 异常时如何处理 |
| --- | --- | --- |
| 创建与描述 | 一份覆盖全部大块的快照，可按块初始化后交给 TE | 创建失败不交付实例，登记失败不开放该池 |
| 对象申请 | 原首地址，配合申请时的长度提交读写 | 找不到连续区间时返回 `nullptr`，现有对象继续有效 |
| 对象归还与退出 | 对象空间由原池复用。更换 TE 时，已缓存对象可保留 | 注销忙时保留旧实例和整批资源。销毁分配器前须另行确认所有使用均已结束 |

### 3.2 用例总表

| 用例 | 使用者 | 场景 | 需要什么 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker | 多设备建池 | 目标 1，准备大块并复用登记 | [FabricMem 多设备分配](#fabricmem-多设备分配) | IT1 |
| UC2 | Worker 或框架 | 对象读写 | 目标 3，传递子区间 | [分配与归还](#分配与归还) | IT2、IT4 |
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
    BufferAllocator *-- "1..n" NativeBlock : 持有
    NativeBlock *-- "1" Arena : 绑定
    BufferAllocator ..> MemoryDesc : 返回快照
    MemoryDesc *-- Block : 保存属性
    Block --> SharedMapping : 可选映射
```

`Create` 按 `Type` 选择子类。各实现通过同一基类交付地址。图中的 `NativeBlock` 和 `Arena` 表示私有资源。每块绑定自己的 arena，编号和回调上下文只在分配器内部使用。`Block` 和 `SharedMapping` 是 `MemoryDesc` 的嵌套值类型。快照中保存的地址和文件描述符均为借用。

### 4.2 开发视图

公开接口见 [`buffer_allocator.h`](../api/include/datasystem/buffer_allocator.h)。分配器和 TE 共享 [`resource_desc.h`](../api/include/datasystem/resource_desc.h) 中的资源定义，命名空间为 `datasystem::v2`。

`allocator/` 与 `transfer_engine/`、`plugin/` 同级。公共头文件直接安装到 `include/datasystem/`。主库提供工厂入口，共用加载框架按类型装配实现。原生运行时依赖留在相应插件中。

```text
yuanrong-datasystem/
├── include/datasystem/       buffer_allocator.h、resource_desc.h
├── tests/ut/allocator/       布局、空间复用、失败回滚与登记联调
└── allocator/
    ├── factory.h       内部工厂声明及初始化约定
    └── buffer/        工厂入口、参数校验与布局管理
        ├── native/    SHM、FabricMemory 和设备内存的获取与释放
        └── arena/     jemalloc 回调、选块、分配与归还
```

#### 按类型装配内存分配器

`BufferAllocator::Create` 先按 `type` 确定实现，再向[共用加载器](../plugin/详细设计.md#51-调用接口)请求 `BufferAllocatorFactory`。以 SHM 为例，插件在自己的实现文件中导出一次。

[`BufferAllocatorFactory`](../api/allocator/factory.h) 使用 `datasystem.buffer_allocator/1`。`SHM` 映射为 `shm`，`FABRIC_MEMORY` 映射为 `fabric`。`DEVICE` 按所选运行时映射到对应设备内存实现，不能仅凭设备编号推断厂商。工厂调用 `Create(capacity, extraArgs, out)`，内部先无参构造具体类，再调用 `Status Initialize(uint64_t capacity, const std::string &extraArgs)`。初始化失败时析构临时实例并返回原始错误。该方法仅供[工厂适配](../plugin/详细设计.md#工厂签名与创建责任)使用，应用接口保持不变。

```cpp
DS_EXPORT_PLUGIN(BufferAllocatorFactory, "shm", ShmAllocator);
```

框架在首次加载前校验 SHA-256。已加载的库和工厂可复用。每个实例独立持有原生资源、arena 和轮转位置。分配器创建不触发 TE 登记或 Transport 启动。

#### 单实例建池

1. 具体实现在创建时解析一次 `extraArgs`，核验正容量、字节数换算、`size_t` 表示范围、设备和布局约束。先确定全部大块的数量、顺序、大小和对齐要求。
2. 在对应上下文中逐块获取原生资源，保存基址、长度、属性和对称释放所需的句柄。SHM 按实际共享映射组织大块，普通池可使用一段稳定的 `memfd` 映射。已有多映射和专用收发区保留各自布局。设备内存由选定运行时在指定设备上分配。
3. 逐块建立[专用 arena](#每个大块绑定一个-arena)。全部就绪后才把实例移交给空的 `out`。`Describe()` 按既定顺序返回所有块的属性，不再次申请内存。
4. 中途失败时，先清理当前部分完成的资源，再按创建的逆序回收已取得的资源。先销毁 arena，再释放其回调上下文和底层大块。保持 `out` 为空并返回原错误。清理未确认的资源保留上下文并隔离，禁止重新交付。

### 4.3 关键交互

#### FabricMem 多设备分配

##### 按设备创建独立大块

DataSystem 的 `HccsFabricMem` 模式依赖 ACL 设备上下文和 ADXL 进程级虚拟内存管理器。当前路径由 Worker 先调用 `te.Initialize()`，确保已启用 FabricMem 的 HIXL 后端完成初始化，再调用 `BufferAllocator::Create`。若 TE 只启用了其他后端，则仍缺少 FabricMem 的初始化条件，Worker 应在建池前报告配置错误。

该顺序仅约束依赖这条初始化路径的冷启动。SHM 可以独立建池。运行时已由宿主准备好的设备内存也可直接创建。分配器不创建 HIXL 引擎，也不接收 TE、会话或注册句柄。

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

**登记。** 宿主调用一次 `te.RegisterMemory(allocator.Describe())`。TE 直接使用大块的类型、分配设备和已知映射信息，按需通过 `Platform` 获取主机 NUMA 分布等缺失信息。Transport 在注册时确认自身访问条件。每块至少有一个后端就绪才能发布。可选后端明确不支持时仅排除该路径。实际探测或原生注册出错时，TE 回滚本批新增登记并返回原错误。宿主只检查整批登记结果。

- [SHM Transport](../transfer_engine/SHM详细设计.md#shm-建链与一次拷贝) 核验目标共享对象、完整映射、连续偏移和权限。首次选中该路径时由两端后端完成 FD 传递和映射，宿主无需处理建链。发起方可直接使用未登记的普通 DDR。
- `HccsFabricMem` 模式下，HIXL Transport 默认按分配器给出的原始逻辑设备注册。显式全量模式按配置绑定全部引擎。任何规定的绑定失败均使该批失败。TE 不从当前设备或 NUMA 节点推断归属。

**重建 TE。** Worker 保持分配器、大块、缓存对象和必要的运行时环境有效。按[登记与回收](#登记与回收)解除旧登记。新 TE 初始化后，Worker 用原快照和原权限重新登记。[HIXL Transport](../transfer_engine/HIXL详细设计.md#引擎与内存的归属) 在自己的引擎上取得新句柄。Worker 发布新实例的段描述。若访问方仍持有同一 `peer` 的有效引用，按[段刷新规则](../transfer_engine/SegmentManager详细设计.md#段引用的关闭与刷新)保留句柄，重新核验实例和授权，弃用旧连接与凭据。访问方 TE 重建、`peer` 改变或旧引用已关闭时才需重新打开段。

**对象分配。** Worker 调用 `Allocate` 取得对象地址。TE 按地址找到覆盖请求的登记，HIXL 复用对应引擎和句柄。TE 和 Transport 均不读取 arena 编号或分配器内部状态。

**登记失败。** 若第 4 块登记失败，TE 逆序撤销本次新增的登记并返回原错误，Worker 暂不开放该池。全部大块仍归分配器持有。只有注册清理和访问结束均已确认，宿主才能决定重新登记或销毁实例。

#### 调用方复用已登记的收发区

独立应用或 SDK 可以在初始化时创建 `BufferAllocator`，调用 `te.RegisterMemory(allocator.Describe())` 登记底层大块，随后按请求申请区间。写入时由调用方按需拷入数据并提交该区间的首地址。读取时由调用方在传输成功后取用或拷出数据。确认相关访问和业务使用都已结束，才可归还区间。销毁底层大块前须先注销登记。详见[发起方缓冲的登记要求](../transfer_engine/SegmentManager详细设计.md#发起方缓冲的登记要求)。

#### 分配与归还

##### 每个大块绑定一个 arena

SHM、FabricMemory 和 HBM 共用一份私有的 jemalloc 适配代码。每个原生大块绑定一个显式创建的 arena，即只从该块取用对象空间的分配单元。块的基址、长度、arena 编号、分配标志和回调上下文随实例存活。宿主和 TE 只看到 `MemoryDesc` 中的大块属性。

1. 通过 `arenas.create` 使用默认回调建立 arena，确保管理元数据分配在主机上。在该 arena 接受任何对象申请前，安装本块的 `arena.<i>.extent_hooks`。回调及其上下文的地址保持稳定，直至 arena 销毁。
2. jemalloc 需要新的连续页区间时，分配回调从所属大块中取页。检查指定地址、对齐、加法溢出和块尾边界，用原子比较交换推进该块的游标。无法满足要求时返回失败，禁止从池外补页。游标只记录已交给 jemalloc 的范围，归还对象时不回退。
3. 在块内由 jemalloc 管理切分、合并与空闲区间复用。归还页时保持原映射和整块登记有效。归还单个对象不会解除映射或对大块打洞。分配器销毁时，原生分配方负责释放底层资源。

初始化阶段可沿用 DataSystem 的 `FakeAllocate`，尝试一次大额申请并归还，让 jemalloc 提前接管连续页面。该操作仍使用原始大块。后续申请直接复用空闲区间。

**设备内存。** 沿用 DataSystem 的 `DEV_DEVICE` 和 `FlexibleMmap` 对接方式。设备运行时通过 `aclrtMalloc` 或 `cudaMalloc` 等接口取得真实 HBM。回调交付这段设备地址空间中的页，`Allocate` 直接返回设备指针。主机只管理分配元数据，无需建立同尺寸主机映射或转换地址。设备内存回调不得调用主机页提交、回收或清零操作，也不得开启 CPU 对载荷的调试填充。销毁时，在对应的设备上下文中释放大块，再解除对运行时的依赖。

##### 单块分配与多块轮转

初始化时为每块预计算 `MALLOCX_ARENA(id) | MALLOCX_TCACHE_NONE | MALLOCX_ALIGN(alignment)`。显式指定 arena 并禁用线程缓存，保证对象来自所选大块。SHM 和 FabricMemory 默认按 64 B 对齐。适配 Worker 的对齐配置时，在创建实例时校验其为2 的幂且在 1～4096 B 范围内。HBM 按设备运行时要求校验对齐。

```mermaid
flowchart TD
    A["Allocate 正长度"] --> B{"只有一块？"}
    B -->|是| C["直接选择该块"]
    B -->|否| D["原子递增，取模选择起点"]
    C --> E["datasystem_mallocx(size, flags)"]
    D --> E
    E -->|成功| F["返回分配首地址"]
    E -->|失败| G{"还有未尝试的块？"}
    G -->|有| H["按原顺序选择下一块"]
    H --> E
    G -->|无| I["返回 nullptr"]
```

- `Allocate(0)` 直接返回 `nullptr`。单块路径只调用一次 `datasystem_mallocx(size, flags)`，无需原子选块。
- 多块时用 `next_.fetch_add(1, std::memory_order_relaxed) % N` 选择起点。首选失败才向后轮转，每块至多尝试一次。改选成功后将后续起点调整到命中块的下一块。轮转位置只影响候选顺序。可否分配由 jemalloc 判断，不按估算空闲量提前跳过恰好够用的块。
- `Free(nullptr)` 直接返回。其余调用以原首地址执行 `datasystem_dallocx(addr, MALLOCX_TCACHE_NONE)`。允许跨线程归还，申请与归还必须使用同一份 jemalloc 运行库。jemalloc 根据自身元数据完成定位和回收。

分配与归还无需逐笔查询实际大小、探测 NUMA 或调用 TE。归还时无需遍历大块。封装层不维护第二份逐对象索引，不加整池锁。jemalloc 内部负责并发分配和归还的同步。

#### 登记与回收

对于框架已有的 DDR 或 HBM，应用用 `std::vector<std::pair<void *, size_t>>` 收集各范围的首地址和字节数，调用 `te.RegisterMemory(ranges)`。注销时传入同一批范围。

两种登记方式均可省略第二个参数 `mode`，默认允许对端读写。宿主可传入 `Permission::RDONLY` 或 `Permission::WRONLY` 限定方向。同一批次共用一个模式。TE 将 `mode` 原样传给 `RegisterBuffer`，作为对端权限上限。该上限不改变本地访问能力，也不写入 `MemoryDesc`。TE 在[打开段时](../transfer_engine/SegmentManager详细设计.md#发布与授权)确认对端的实际权限。[TE 登记流程](../transfer_engine/SegmentManager详细设计.md#登记和注销已有内存)与 [HIXL 接入](../transfer_engine/HIXL详细设计.md)分别定义通用登记和后端注册条件。

| 操作 | 宿主须确认的条件 | 结果 |
| --- | --- | --- |
| 归还单个对象 | 停止该对象的旧提交和重试，确认排队任务、在途访问及业务引用均已结束 | 用原首地址调用 `Free`。大块登记和其他对象保持有效 |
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
        std::optional<int32_t> deviceId = std::nullopt;  /**< Allocation device, if applicable. */
        std::optional<SharedMapping> shm = std::nullopt; /**< Shared mapping, if available. */
    };

    std::vector<Block> blocks;  /**< All initialized native blocks of this allocator. */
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
| 池内分配 | 每块的 arena、分配标志、取页游标和回调上下文。jemalloc 维护对象占用 | 同时在用的对象不重叠。多块共用实例内的原子轮转位置。允许在另一线程归还 |
| 传输登记 | TE 持有后端登记，分配器保留原生大块 | 对象归还不触发注销，注销完成不代替对象归还 |

申请失败不改变已交付对象的地址或内容。回收使用原首地址，与最后一次传输的偏移和长度无关。进程重启后旧虚拟地址失效。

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
/**
 * @brief Manage local memory blocks. The caller keeps allocations alive through the last access.
 */
class BufferAllocator {
public:
    /** @brief Choose the native source of memory for this allocator. */
    enum class Type { SHM, FABRIC_MEMORY, DEVICE };

    /**
     * @brief Destroy the allocator after all allocations and registrations have been released.
     */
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

    /**
     * @brief Describe the initialized native blocks without allocating object space.
     * @return A snapshot of all initialized blocks and their known attributes.
     */
    virtual MemoryDesc Describe() const = 0;

    /**
     * @brief Allocate one contiguous range from an initialized block.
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
 * @param[in] te Initialized engine that will own the registration.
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

**内存类别与实现类型。** 内存按介质分为主机 DRAM（DDR）和设备 HBM。`Type` 选择资源的获取方式，不能用来断言传输协议可用。下表中的 JSON 字段用于演示各实现的配置差异。

| `Type` | 内存类别 | `extraArgs` 示例 | 创建时检查 |
| --- | --- | --- | --- |
| `SHM` | DRAM | `{}` | 共享映射和容量约束。共享方式不改变介质类别 |
| `FABRIC_MEMORY` | DRAM | `{"deviceId":3}` 或 `{"deviceIds":[3,11]}` | 两种写法互斥，统一为有序逻辑设备列表。设备非空、可见且无重复。每设备等分后为 1 GiB 的正整数倍 |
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

**分配开销。** 每块保存常量规模的回调和选块信息，实例只需一个多块轮转位置。实际可交付容量受页粒度、对齐、大小分级和碎片影响。单块申请和非空归还各调用一次 jemalloc，多块申请最坏尝试全部大块一次。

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

- 独立创建两个 SHM 分配器，验证工厂复用、实例互不影响，未加载同名 SHM Transport。注入第 N 块获取、arena 创建和回调安装失败，验证逆序清理、空出参和原始错误。
- 验证零容量、容量换算溢出、错误 JSON、设备列表为空或重复、单复数配置同时出现时不会交付实例。
- 验证零长度、空指针、对齐、指定地址及块尾边界。单块不触发轮转，首选成功不访问后续块，恰好够用时仍尝试。构造两块各余 3 MiB，申请 4 MiB 时返回 `nullptr`，不得从池外分配。
- 多线程交错申请和跨线程归还，检查活跃范围不重叠且均在所属块内。释放大量小对象后再次申请大对象，验证页复用、碎片影响及游标边界。

### 8.2 集成与系统测试

| 测试 | 用例与目标 | 验证方法和断言 |
| --- | --- | --- |
| IT1 | UC1，目标 1 | 在 16 个设备上申请 256 GiB，检查 `Describe()` 返回的单份描述覆盖 16 块内存，每块 16 GiB、设备归属正确、地址范围互不重叠。对不等分或不满足对齐的容量，确认未发生原生分配。设备 3 分配、设备 7 的线程登记时，默认只在设备 3 对应的引擎上注册。再显式启用全量注册，检查大块和引擎数量均不变。两次建池的原生注册次数分别为 16 和 256，反复申请和归还 4 MiB 对象不增加注册次数。 |
| IT2 | UC2，目标 3 | 交错访问不同块的对象，核对每个对象使用的引擎、范围、数据内容和完成状态。拒绝跨块请求，内部地址不能用于注销。 |
| IT3 | UC3，目标 4 | 注入部分分配失败、HIXL 绑定失败、可选后端原生注册错误、批内单块注销忙和迟到完成。验证登记失败整批回滚、注销忙时保留整批并可重试。不得提前释放或重复归还。同一块由两个实例登记时，两份登记均结束后才能释放。 |
| IT4 | UC2，目标 1、3 | 在设备上分配 HBM，检查结果直接位于原始设备区间，执行设备写入和读回。反复分配、归还、销毁，检查无 CPU 对载荷的访问、无额外主机镜像、无运行时资源泄漏。 |

### 8.3 性能与恢复验证

- 固定请求大小、对齐、并发度和缓存设置，对照直接调用同一 jemalloc 的基线，比较单块、多块首选命中、轮转改选和跨线程归还的吞吐与时延。另行统计初始化成本。
- 固定总容量、请求大小和并发度，对比单设备与多设备的吞吐、P99 时延、各引擎负载分布、初始化时间和稳态注册次数，核实多设备带来的实际收益。

- 验证当前 `HccsFabricMem` 冷启动时先准备 HIXL 运行时。保留对象重建 TE，注入一次注销忙，确认旧实例仍在，注销成功后再退出。检查新登记可访问原地址及内容，旧句柄不再生效。
