# BufferAllocator 本地内存分配设计

应用既可以向系统申请一块长期使用的内存，也可以从本地池中反复取得小块空间。`BufferAllocator` 为两种用法提供相同的申请和归还接口。**一次分配交付一个可独立归还的 `Buffer`，对应当前地址域中的一段连续虚拟地址。**

宿主持有原始 `Buffer`，只把内存地址和长度交给 TransferEngine（TE）。池化时，一次大块登记可覆盖多个对象。两类分配器的分工见 [Allocator 概要设计](概要设计.md#22-设计原则与职责边界)，位置交付与请求字段见 [TE 资源寻址](../transfer_engine/概要设计.md#一项请求如何定位两端)。

## 1. 分配与归还

调用方在创建分配器时选择内存来源和分配方式。原生分配器向操作系统或设备运行时申请内存。池化分配器从上游取得大块内存，或使用宿主已经准备好的大块内存，在块内分配和复用对象空间。

```cpp
class BufferAllocator {
public:
    virtual ~BufferAllocator() = default;

    /**
     * @brief Allocate one contiguous buffer in the local address space.
     * @param[in] size Requested length in bytes. Must be positive.
     * @param[out] buffer Empty handle that receives the allocation on success.
     * @return OK on success, K_INVALID for an invalid request, or
     *         K_OUT_OF_MEMORY if no suitable range is available.
     */
    virtual Status Allocate(size_t size, Buffer &buffer) = 0;

    /**
     * @brief Return a buffer to the allocator that issued it.
     * @param[in,out] buffer Live allocation. Invalidated only on success.
     * @return OK on success, K_INVALID for a foreign or invalid handle,
     *         or K_NOT_READY if the allocator still has outstanding uses.
     */
    virtual Status Free(Buffer &buffer) = 0;
};
```

申请失败时输出保持为空，平台错误通过 `Status` 传回。归还失败时调用方保留句柄，并按错误原因处理。调用方须先结束其他组件对该范围的使用，分配器无法通过地址判断外部设备是否仍在访问。池内归还成功后，该位置可以再次分配，底层大块内存仍由原所有者持有。

| 实现 | 取得空间的方式 | 归还时的动作 |
| --- | --- | --- |
| `HostBufferAllocator` | 按配置申请主机内存，满足对齐、NUMA 和锁页要求 | 通过原系统接口释放 |
| `DeviceBufferAllocator` | 在指定设备上下文中申请 HBM | 在对应设备上下文中释放 |
| `FabricBufferAllocator` | 在指定设备上下文中分配 FabricMem 主机内存，保存原生映射和设备信息 | 按原分配方式解除映射、释放该块 |
| `PooledBufferAllocator` | 选择一个满足要求的大块，在其中划出连续范围 | 将该范围归还给所属大块的分配器，保留整块内存 |

## 2. 分配器组合

池化分配器与原生分配器均实现 `BufferAllocator`。宿主按工作负载选择分配策略。变长对象可复用 DataSystem 的 jemalloc 分配逻辑，固定大小的 KV Cache 块可使用空闲链表。策略及其内部索引对调用者透明。

| 组合方式 | 大块内存由谁持有 | 适用场景 |
| --- | --- | --- |
| 直接使用原生分配器 | 调用方 | 申请一块长期使用的 DDR 或 HBM |
| 池化分配器向上游申请大块 | 池化分配器持有上游交付的 `Buffer`，池退出时归还 | 应用频繁申请和归还临时缓冲 |
| 宿主将已有大块交给池管理 | 宿主持有原始 `Buffer`，池仅管理其中的空闲范围 | Worker 在启用池前逐块登记，停用后逐块注销 |

同一范围同时只能有一个分配器决定哪些字节可以再次分配。池记录每次申请所属的大块、实际占用和归还位置。对象不能跨越两个独立大块。若两个大块各剩 3 MiB 的连续空间，一次 4 MiB 的申请无法由这两个区间拼成。固定容量的池找不到合适范围时返回 `K_OUT_OF_MEMORY`。

## 3. FabricMem 多设备分配

### 3.1 按设备创建独立大块

Worker 配置有序的逻辑设备列表和总容量。使用 ADXL 静态分配接口时，需先准备 ACL 设备上下文和进程级虚拟内存管理器。启用 FabricMem 的 HIXL 初始化路径可完成这项准备。`FabricBufferAllocator` 在初始化池时按设备逐块分配，每个设备对应一个独立的 `Buffer`。各块的虚拟地址可以不相邻。单设备沿用同一规则。

多块申请是 `FabricBufferAllocator` 的专用操作。下列声明属于该具体类，其他分配器仅需实现第 1 节的接口。

```cpp
/**
 * @brief Allocate one independent host buffer per configured device.
 * @param[in] totalBytes Total capacity to divide equally across the devices.
 * @param[out] blocks Empty vector receiving buffers in device-list order.
 * @return OK after all blocks are ready, K_INVALID for an invalid layout,
 *         or the allocation error. No partial result is published.
 */
Status AllocateBlocks(size_t totalBytes, std::vector<Buffer> &blocks);
```

1. 检查设备列表非空且无重复、总容量非零且能按设备数整除。按 DataSystem 的 FabricMem 配置，每块大小还须为 1 GiB 的整数倍。不满足时在申请前返回 `K_INVALID`。
2. 按设备列表在相应 ACL 上下文中申请各块。在 Ascend 平台侧记录每块的基址、实际长度、分配方式和逻辑设备。分配时的设备影响 NUMA 放置，但同一个 NUMA 节点可对应多个设备。
3. 全部成功后按设备列表顺序交付。单块 `Allocate` 仍只返回一个 `Buffer`，多个配置设备可按轮转选取。批量申请显式指定每一块的设备，不依赖单块申请的轮转位置。
4. 任一块失败时，分配器撤销本批已取得的分配，输出保持为空。若底层清理未完成，由分配器保留记录并隔离相关范围，禁止重新交付。

### 3.2 每块登记一次，按对象重复使用

以配置 16 个设备、总容量 256 GiB、只在原分配设备上注册的 Worker 为例。宿主取得 16 个独立的 16 GiB 大块。下表给出其中三块的使用方式。

| 分配设备 | 原生内存 | HIXL 注册 | 池内对象示例 |
| --- | --- | --- | --- |
| 0 | 第 0 块，16 GiB | 引擎 0 | 对象 A 占 4 MiB，对象 B 占 8 MiB |
| 3 | 第 3 块，16 GiB | 引擎 3 | 对象 C 占 4 MiB |
| 15 | 第 15 块，16 GiB | 引擎 15 | 对象 D 占 2 MiB |

```mermaid
sequenceDiagram
    participant W as Worker
    participant F as FabricBufferAllocator
    participant T as TransferEngine
    participant P as PooledBufferAllocator
    W->>F: AllocateBlocks，申请总容量
    F-->>W: 按设备返回多个 Buffer
    loop 每个原生大块
        W->>T: RegisterMemory，传入基址和长度
        T-->>W: 返回登记结果
    end
    W->>P: 将已就绪的大块交给池管理
    loop 每次对象读写
        W->>P: Allocate，申请对象空间
        P-->>W: 返回块内的 Buffer
        W->>T: TransferSync，使用对象地址和长度
        T-->>W: 传输结束
        W->>P: 旧授权失效且访问结束后归还对象
    end
    W->>P: 停止分配，等待所有对象归还
    loop 每个原生大块
        W->>T: 撤销发布并注销整块登记
        T-->>W: 确认该块不再被访问
        W->>F: Free，归还原生大块
    end
```

**初始化。** 宿主按块调用 `te.RegisterMemory(block.Data(), block.Size())`。HIXL 后端核对原生分配记录并在对应引擎上注册。TE 登记成功表示至少一个后端就绪。要求使用 HIXL 的服务还须在发布时核验各块的 HIXL 就绪状态。HIXL 后端分别保存各块的注册基址、长度和句柄。宿主继续持有原始分配。

**对象分配。** `PooledBufferAllocator` 可复用 DataSystem 的多 arena 组织方式，每块对应一个 arena，按轮转选择起始块，空间不足时再尝试其他符合条件的块。对象始终归还给实际分配它的块。TE 按请求地址命中覆盖该对象的登记，HIXL 后端复用注册时选定的引擎。TE 无需感知 arena。HIXL 后端在登记时核验平台提供的设备和映射信息，不持有分配器，也不查询其空闲区间。

**性能目标。** 按设备分块为并发请求提供多个可独立执行传输的引擎，避免所有对象集中在单个引擎上。上述配置在初始化时进行 16 次 TE 登记和 16 次 HIXL 原生注册。对象复用不增加注册次数。一次对象传输只使用所属块的注册，单个对象的带宽不会自动叠加多个引擎的带宽。

**回滚。** 若第 4 块登记失败，宿主停止启用该池，撤销本批已建立的授权和登记。仅在每块均确认无在途访问、注册已清理后，才将该块交还原分配器。无法确认是否仍被设备访问的块保留原分配并隔离。

## 4. 登记与回收

应用可直接登记框架已有的 DDR 或 HBM。登记不转移内存所有权，向其他进程开放内存还需[发布获准范围](../segment/详细设计.md)。[TE 登记流程](../transfer_engine/详细设计.md#21-登记和注销已有内存)与 [HIXL 接入](../transfer_engine/详细设计.md#65-hixl)分别定义通用登记和后端注册条件。

- **复用对象空间。** `Request.source` 可指向已登记范围内部。宿主固定对象版本，校验整个读写范围，撤销旧授权且确认所有旧访问结束后才能归还对象。下一次分配使用新的对象身份。硬件凭据不能限制到授权范围时，跨隔离域访问应走受信代理或拒绝。
- **注销大块。** 池停止接收申请且所有对象均已归还后，宿主撤销相关发布，按原始基址调用 `te.UnregisterMemory(addr)`。返回 `K_NOT_READY` 时保留内存和登记记录，等在途访问排空后重试。一个 TE 实例注销成功不影响其他实例。
- **释放大块。** 宿主确认各实例均已注销、视图已归还、其他设备访问均已结束后，由原所有者逐块释放。地址再次使用时重新登记，旧的授权和注销重试不得作用于新分配。

[MemoryEngine](../memory_engine/README.md) 后续可复用本地分配器，负责跨节点的内存申请和直接访问。本地申请、池化和传输均可独立使用。

## 5. 验收

- 在 16 个设备上申请 256 GiB，检查每块 16 GiB、设备归属正确、地址范围互不重叠。对不等分或不满足对齐的容量，确认未发生原生分配。
- 在设备 3 分配，由绑定设备 7 的线程登记，确认只在设备 3 对应的引擎上注册。反复申请和归还 4 MiB 对象，原生注册次数始终为 16。
- 交错访问不同块的对象，核对每个对象使用的引擎、范围、数据内容和完成状态。拒绝跨块请求，内部地址不能用于注销。
- 注入部分分配失败、登记失败、注销忙和迟到完成。不得提前释放或重复归还。同一块由两个实例登记时，两份登记均结束后才能释放。
- 固定总容量、请求大小和并发度，对比单设备与多设备的吞吐、P99 时延、各引擎负载分布、初始化时间和稳态注册次数，核实多设备带来的实际收益。
