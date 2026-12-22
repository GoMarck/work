# BufferAllocator 本地内存分配设计

`BufferAllocator` 为 Worker、推理框架等宿主管理本地缓存空间，配合 TransferEngine（TE）和规划中的 MemoryEngine 使用。**一次 `Allocate` 交付一个可独立归还的 `Buffer`，对应当前地址域中的一段连续虚拟地址。**

宿主通过 `te.RegisterMemory(allocator.Describe())` 一次登记实例中已就绪的所有大块。对象分配后，宿主持有原始 `Buffer`，TE 按对象地址和长度复用整块登记。两类分配器的分工见 [Allocator 概要设计](概要设计.md#22-设计原则与职责边界)，位置交付与请求字段见 [TE 资源寻址](../transfer_engine/概要设计.md#一项请求如何定位两端)。

## 1. 分配与归还

宿主通过 `BufferAllocator::Create(type, capacity, extraArgs, out)` 创建实例。工厂按 `type` 选择具体子类。该实现解析 JSON 字符串，核验容量、设备和布局约束，完成初始化后通过基类接口交付实例。业务只需调用 `Allocate` 和 `Free`，不依赖子类或池的组织方式。

**内存类别与实现类型。** 内存按介质分为主机 DRAM（DDR）和设备 HBM。`Type` 选择资源的获取方式，不能用来断言传输协议可用。下表中的 JSON 字段用于演示各实现的配置差异。

| `Type` | 内存类别 | `extraArgs` 示例 | 创建时检查 |
| --- | --- | --- | --- |
| `SHM` | DRAM | `{}` | 共享映射和容量约束。共享方式不改变介质类别 |
| `FABRIC_MEMORY` | DRAM | `{"deviceId":3}` | Ascend 亲和的主机内存，检查设备与分块要求 |
| `DEVICE` | HBM | `{"deviceId":0}` | 指定设备的运行时与内存约束 |

`capacity` 为实例可管理的总字节数，必须大于零。`type` 和 `capacity` 由工厂参数提供，所选实现只在创建时解析 `extraArgs`。JSON 顶层须为对象，缺少必填字段、字段类型错误或配置不合法时返回 `K_INVALID`。创建失败时清理本次取得的资源，保持空出参。

**登记所需的描述。** `Create` 成功后，`Describe()` 直接按值返回一个只读的 `MemoryDesc`。其中每个原生大块各有自己的基址、长度和分配时已知的属性，例如共享映射信息或 FabricMemory 的分配设备。描述不包含对象索引、空闲表和归还凭据。读取描述不会触发资源申请、平台探测或后端注册。

```cpp
class MemoryDesc;  // Read-only description of the allocator's initialized memory blocks.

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
    /// @return One read-only descriptor covering all ready blocks and their known attributes.
    virtual MemoryDesc Describe() const = 0;

    /**
     * @brief Allocate one contiguous buffer in the local address space.
     * @param[in] size Requested length in bytes. Must be positive.
     * @param[out] buffer Empty handle that receives the allocation on success.
     * @return K_OK on success, K_INVALID for an invalid request, or
     *         K_OUT_OF_MEMORY if no suitable range is available.
     */
    virtual Status Allocate(size_t size, Buffer &buffer) = 0;

    /**
     * @brief Return a buffer to the allocator that issued it.
     * @param[in,out] buffer Live allocation. Invalidated only on success.
     * @pre The caller has ended all uses of this allocation.
     * @return K_OK on success or K_INVALID for a foreign or invalid handle.
     */
    virtual Status Free(Buffer &buffer) = 0;
};
```

申请失败时输出保持为空，平台错误通过 `Status` 传回。归还失败时调用方保留句柄，并按错误原因处理。调用方须先结束其他组件对该范围的使用，分配器无法通过地址判断外部设备是否仍在访问。池内归还成功后，该位置可以再次分配，底层大块内存仍由原所有者持有。

## 2. 原生资源获取与空间管理

`BufferAllocator` 的实现分开处理两个问题。

| 内部职责 | 处理内容 | 变化示例 |
| --- | --- | --- |
| 原生资源获取 | 在正确的运行时上下文中申请、映射和释放资源，保留对称释放所需的信息 | SHM 使用共享映射，FabricMemory 在相应设备上下文中申请主机内存，HBM 由设备运行时分配 |
| 空间管理策略 | 维护可用范围、对齐、实际占用与归还记录，按负载选择分配方式 | 变长对象可复用 DataSystem 的 jemalloc 分配逻辑，定长 KV Cache 块可使用空闲链表 |

`Free` 归还的是本次申请对应的区间。池内对象归还后，底层大块仍可用于其他对象，原有的 TE 登记继续有效。TE 负责探测 NUMA 分布、验证可用传输后端，分配策略无需维护传输拓扑。

同一范围同时只能有一个分配器决定哪些字节可以再次分配。池记录每次申请所属的大块、实际占用和归还位置。对象不能跨越两个独立大块。若两个大块各剩 3 MiB 的连续空间，一次 4 MiB 的申请无法由这两个区间拼成。固定容量的池找不到合适范围时返回 `K_OUT_OF_MEMORY`。

## 3. FabricMem 多设备分配

### 3.1 按设备创建独立大块

以下以 Worker 的等分配置说明多设备分配约束。使用 ADXL 静态分配接口前须准备 ACL 设备上下文和进程级虚拟内存管理器。启用 FabricMem 的 HIXL 初始化路径可完成这项准备。内存获取与引擎上的传输注册分别完成。

1. 配置的设备列表非空且无重复，总容量须能按设备数整除。本例沿用 DataSystem 的布局约束，每块大小为 1 GiB 的整数倍。配置不合法时，申请前返回 `K_INVALID`。
2. 在相应设备上下文中分别取得大块。各块的虚拟地址可以不相邻。分配设备会影响内存放置，同一 NUMA 节点可以对应多个设备。
3. 初始化中途失败时，撤销本批已取得的资源。若底层清理尚未完成，保留记录并隔离相关范围，禁止重新交付。

大块是登记和复用的单位。每次业务 `Allocate` 仍只交付一段连续的对象空间。

### 3.2 每块登记一次，按对象重复使用

假设 Worker 配置了 16 个设备，总容量 256 GiB，且只在原分配设备上注册。此时共需准备 16 个独立的 16 GiB 大块。下表给出其中三块的使用方式。

| 分配设备 | 原生内存 | HIXL 注册 | 池内对象示例 |
| --- | --- | --- | --- |
| 0 | 第 0 块，16 GiB | 引擎 0 | 对象 A 占 4 MiB，对象 B 占 8 MiB |
| 3 | 第 3 块，16 GiB | 引擎 3 | 对象 C 占 4 MiB |
| 15 | 第 15 块，16 GiB | 引擎 15 | 对象 D 占 2 MiB |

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
        T->>T: 核验属性并向可用后端登记
    end
    T->>T: 核验所有大块是否满足后端要求
    T-->>W: 返回整批登记成功
    loop 每个对象的生命周期
        W->>A: Allocate 申请对象空间
        A-->>W: 返回块内的 Buffer
        W->>W: 持有对象并确认可访问范围
        W->>T: TransferSync 使用对象地址和长度
        T-->>W: 传输结束
        W->>W: 撤销旧授权并确认所有访问和引用结束
        W->>A: Free 归还对象空间
    end
    Note over W,A: 停止新分配，等待所有对象归还
    W->>T: 撤销发布并用原 MemoryDesc 调用 UnregisterMemory
    T->>T: 停止整批新访问并逐块排空和注销
    T-->>W: 确认整批注销成功
```

**登记。** 宿主调用一次 `te.RegisterMemory(allocator.Describe())`。TE 逐块读取分配时记录的属性，必要时通过 `Platform` 补充探测内存类型、设备归属或 NUMA 分布。每个后端再核验自身的访问条件。TE 默认要求每个大块至少有一个就绪的后端。若配置要求 FabricMemory 必须支持 HIXL，TE 须确认每个相关大块在 HIXL 上就绪才返回成功。宿主只检查整批登记结果。

- SHM 后端须能确认完整范围属于可共享的映射，跨进程使用还需对端有权取得并访问该映射。仅凭同机和 DRAM 类型无法确认。
- HIXL 仅在原分配设备注册时，须有可核验的分配设备信息。当前线程所在设备和 NUMA 编号均不能代替该信息。无法核验时排除该路径。

**对象分配。** 实现可在每块内存中维护一个 arena，按轮转选择起始块，再按剩余空间选择落点。对象归还给实际分配它的块。TE 按对象地址找到覆盖它的登记，HIXL 复用已保存的引擎和句柄。TE 无需感知 arena，Transport 无需查询分配器的空闲表。

**性能目标。** 按设备分块为并发请求提供多个可独立执行传输的引擎，避免所有对象集中在单个引擎上。上述配置中，Worker 调用一次 `RegisterMemory`，TE 建立 16 条大块登记，HIXL 完成 16 次原生注册。对象复用不增加注册次数。一次对象传输只使用所属块的注册，单个对象的带宽不会自动叠加多个引擎的带宽。

**回滚。** 若第 4 块登记失败，TE 回滚本次新增的登记，宿主不开放该池。仅在每块均确认无在途访问、注册已清理后，才可释放该块。无法确认是否仍被设备访问的块保留原分配并隔离。

## 4. 登记与回收

对于框架已有的 DDR 或 HBM，应用用 `std::vector<std::pair<void *, size_t>>` 收集各范围的首地址和字节数，调用 `te.RegisterMemory(ranges)`。注销时传入同一批范围。登记不转移内存所有权，向其他进程开放内存还需[发布获准范围](../segment/详细设计.md)。[TE 登记流程](../transfer_engine/详细设计.md#21-登记和注销已有内存)与 [HIXL 接入](../transfer_engine/详细设计.md#65-hixl)分别定义通用登记和后端注册条件。

- **复用对象空间。** `TransferAsync` 受理后，`Wait` 超时不会取消传输，`tasks[i].state` 仍可能为 `PENDING`。宿主必须保持相关内存有效。单项终态只解除该项占用。`Request.source` 可指向已登记范围内部。宿主固定对象版本，校验整个读写范围，撤销旧授权且确认所有旧访问结束后才能归还对象。下一次分配使用新的对象身份。硬件凭据不能限制到授权范围时，跨隔离域访问应走受信代理或拒绝。
- **注销大块。** 池停止接收申请且所有对象均已归还后，宿主撤销相关发布，用原快照调用 `te.UnregisterMemory(desc)`。大块布局和分配属性不变时可直接调用 `te.UnregisterMemory(allocator.Describe())`。返回 `K_NOT_READY` 时保持整批内存有效，待访问排空后用原输入重试。一个 TE 实例注销成功不影响其他实例。
- **释放大块。** 宿主确认各实例均已注销、视图已归还、其他设备访问均已结束后，由原所有者逐块释放。地址再次使用时重新登记，旧的授权和注销重试不得作用于新分配。

[MemoryEngine](../memory_engine/README.md) 后续可协调跨节点内存访问，实际分配和回收仍由资源所在节点执行。

## 5. 验收

- 按类型传入 JSON 字符串。验证零容量、非对象 JSON、缺少所需参数及错误类型均不会交付实例。创建成功后只用基类申请和归还。
- 在 16 个设备上申请 256 GiB，检查 `Describe()` 返回的单份描述覆盖 16 块内存，每块 16 GiB、设备归属正确、地址范围互不重叠。对不等分或不满足对齐的容量，确认未发生原生分配。
- 在设备 3 分配，由绑定设备 7 的线程登记，确认只在设备 3 对应的引擎上注册。反复申请和归还 4 MiB 对象，原生注册次数始终为 16。
- 交错访问不同块的对象，核对每个对象使用的引擎、范围、数据内容和完成状态。拒绝跨块请求，内部地址不能用于注销。
- 注入部分分配失败、必需后端登记失败、批内单块注销忙和迟到完成。验证登记失败整批回滚、注销忙时保留整批并可重试。不得提前释放或重复归还。同一块由两个实例登记时，两份登记均结束后才能释放。
- 固定总容量、请求大小和并发度，对比单设备与多设备的吞吐、P99 时延、各引擎负载分布、初始化时间和稳态注册次数，核实多设备带来的实际收益。
