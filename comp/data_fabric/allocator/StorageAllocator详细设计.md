# StorageAllocator 与 SSD 空间管理

Worker 通过 `StorageAllocator` 预留 SSD 空间并保留原始 `Extent`。SDK 发起 `Set` 时，Worker 向 SDK 交付获准写入的区间。Worker 主动落盘时可直接使用自己持有的位置。两种场景都由 TransferEngine（TE）执行写入。**分配器决定数据在受管范围内的落点，TE 选择传输路径，DataSystem 决定副本何时发布和淘汰。**

[Allocator 概要设计](概要设计.md#43-分配器与-te-如何协作)说明分配器如何与 TE 协作。`StorageAllocator` 管理文件与块设备缓存空间。TE 的 [Storage 资源类别](../transfer_engine/概要设计.md#memory-与-storage)还包括规划中的对象存储。本文不要求 OBS、S3 等服务按文件偏移分配空间。

## 1. 单节点的分配范围

| 分配器 | 一个实例管理什么 | 如何定位分配结果 |
| --- | --- | --- |
| `LocalDiskAllocator` | 本节点一组缓存目录，可分布在多块 SSD 上 | 选中的根目录、具体文件实例和文件内的字节区间 |
| `NvmeAllocator` | 一个 NVMe 命名空间（Namespace）中获准管理的范围 | 命名空间内的字节区间。通过 NVMe-oF 访问同一命名空间时沿用该位置 |

例如，一台 Worker 将 `/mnt/nvme0` 和 `/mnt/nvme1` 两个目录交给同一个 `LocalDiskAllocator`。业务每次只指定大小。分配器在两块盘之间分担负载，决定创建单对象文件还是从已有的容器文件中划出空间。文件数目、对象布局和选盘策略都不改变调用方式。

`NvmeAllocator` 在受管范围内选择可用区间。一个命名空间可以经多条路径访问，连接和队列由传输后端管理。**同一物理范围只能有一份有效的分配状态。** 多条路径、重复打开或在多个 TE 中登记均不能增加可用容量。不同实例独立管理的范围须互不重叠。

### 1.1 创建实例与登记

Worker 使用 `StorageOptions` 配置分配器。初始化时，分配器核验管理范围并取得系统生成的 `StorageID`。Worker 调用 `storage.Describe(desc)` 导出已初始化实例的只读描述，再交给 `workerTe.RegisterStorage(desc)`。两步均成功后，TE 可在自己的段中按 `desc.Id()` 解析该实例的存储位置。

| `StorageDesc` 中的内容 | 本地文件 | NVMe 命名空间 |
| --- | --- | --- |
| 实例身份与访问范围 | 整组缓存目录共用的 `StorageID`、存储类型和访问限制 | `StorageID`、存储类型、授权窗口和访问限制 |
| 定位依据 | 已核验的根目录标识及映射。具体文件在分配时确定 | 子系统 NQN、NSID、稳定身份、逻辑块大小和可达路径 |

- **导出。** `Describe` 读取已有实例信息，不新建文件或设备连接。重复导出和后续 `Allocate` 使用相同的 `StorageID`。同一份创建配置用于另一个独立实例时，须重新核验分配权并生成新标识。
- **登记。** TE 持有描述的不可变副本，调用结束后无需保留调用方的 `desc` 或引用分配器。空闲表、分配策略和回收凭据由分配器保管。TE 结合已装配的后端判断访问能力，后端在选中后准备原生句柄。
- **寿命。** 空间申请和归还独立于登记。TE 重建后可重新登记仍有效的实例。`UnregisterStorage(desc.Id())` 解除登记，原分配仍由宿主持有。外部系统管理的只读文件可由可信宿主提供同样的 `StorageDesc`，无需创建缓存分配器。详见[段与文件成员](../transfer_engine/详细设计.md#22-段与文件成员)。

### 1.2 申请与归还

`StorageDesc` 可默认构造为空，成功导出后可通过 `desc.Id()` 读取实例标识。空描述不能用于登记。申请与归还遵循 [BufferAllocator](BufferAllocator详细设计.md#1-分配与归还) 的接口约定。分配器保留分配身份和实际占用记录。具体实现通过基类提供的受保护方法生成只读描述和分配位置。以下只列出公共接口。`Extent` 描述可访问的位置和长度，偏移与长度均以字节计。

```cpp
// Read-only description of an initialized storage instance.
class StorageDesc {
public:
    StorageDesc() = default;  // Empty until populated by a trusted provider.

    /// @return The immutable ID of a successfully described instance.
    const StorageID &Id() const;

private:
    struct State;
    std::shared_ptr<const State> state_;
    friend class StorageAllocator;
    friend class TransferEngine;
};

struct SpaceInfo {
    uint64_t capacity;       ///< Total managed bytes, counting each physical range once.
    uint64_t freeBytes;      ///< Available bytes across the managed ranges.
    uint64_t maxFreeExtent;  ///< Largest single request currently satisfiable in bytes.
};

class StorageAllocator {
public:
    virtual ~StorageAllocator() = default;

    /// @brief Export this initialized instance's storage access descriptor.
    /// @param[out] out Immutable snapshot on success. Unchanged on failure.
    /// @return K_OK on success or K_NOT_READY if the instance is not initialized.
    virtual Status Describe(StorageDesc &out) const = 0;

    /// @brief Reserve a range without requiring a transfer engine.
    /// @param[in] size Positive number of usable bytes requested.
    /// @param[out] extent Empty handle receiving the allocation on success.
    /// @return K_OK on success, K_INVALID for zero size or K_NO_SPACE if unavailable.
    virtual Status Allocate(uint64_t size, Extent &extent) = 0;

    /// @brief Return a complete allocation after all uses have ended.
    /// @param[in,out] extent Original allocation handle, invalidated only on success.
    /// @return K_OK on success, K_INVALID for a stale or foreign allocation,
    ///         or K_NOT_READY if the allocator detects outstanding uses.
    virtual Status Free(Extent &extent) = 0;

    /// @brief Inspect available space without reserving it.
    /// @param[out] info Consistent snapshot of this instance on success.
    /// @return K_OK on success or an error with the output unchanged.
    virtual Status GetSpaceInfo(SpaceInfo &info) const = 0;
};
```

`LocalDiskAllocator` 返回成功时，文件须已创建或已选定，执行方可凭登记信息和受控的文件定位信息核验并打开对应实例。`NvmeAllocator` 分配前已从管理面或可信配置取得容量、块大小和受管窗口。首次连接设备时由后端复核。

分配器在成功预留时同时更新有效分配记录和容量统计。并发申请不得交付重叠区间。失败时保持原有占用和出参不变。`freeBytes` 可以分散在不同盘或多个区间中。容量快照供调度参考，一次申请能否满足以 `Allocate` 的结果为准。

归还前，宿主须撤销旧授权并确认其他访问和引用均已结束。分配器校验所属实例、分配身份和有效性，只接受一次归还。即使两次分配对应同一个文件的同一偏移，旧记录也不能释放新分配。分配器内部核算对齐填充和实际占用，宿主只能访问有效数据。物理空间何时退还给文件系统由存储实现决定。

### 1.3 Extent 的位置语义

一次传输使用同一个文件或命名空间内的连续区间。`Extent` 可以由分配器交付，也可以由宿主依据已核验的存储描述和访问授权提供，例如只读权重文件中的一个窗口。下表说明位置语义，具体编码由存储实现细化。

| 信息 | 本地文件（`LOCAL_FILE`） | NVMe 命名空间 |
| --- | --- | --- |
| `storageId` | 管理整组目录的实例 | 管理该命名空间受管范围的实例 |
| 文件定位信息 | 必须能定位所属根目录及具体文件实例，并能识别同名文件被替换 | 不携带文件定位信息 |
| `offset` | 有效数据首字节相对文件起点的偏移 | 有效数据首字节相对整个命名空间起点的偏移 |
| `length` | 可访问的有效字节数 | 可访问的有效字节数 |

两块盘都可能存在 `bucket_42.data`，两个文件又都可能在 12 MiB 处存放数据。`StorageID` 和偏移不足以区分这两份数据。分配器交付的位置必须能让 TE 在已登记的根目录中找到正确的文件，不能依靠业务猜测文件名或维护编号。单对象文件没有头部时，`offset` 可以为零。

**分配与访问的寿命。** 宿主持有原始分配，只有原分配方凭有效分配身份才能归还。宿主向其他调用者交付获准子区间时，起点和长度以授权为限。跨进程描述不携带释放凭据、原生句柄或调用方的 `SegmentID`。区间复用后，即使文件和偏移不变，也要拒绝旧授权。

Worker 向 `workerTe` 登记存储实例。SDK 在 `OpenSegment` 时取得 Worker 获准提供的存储描述，在 `Create` 时取得该次分配的授权位置。SDK 不创建同一空间的分配器，也无需重复登记存储。独立应用可将可信宿主提供的 `StorageDesc` 登记到自己的段。

## 2. 从分配位置到传输位置

![StorageAllocator 在两块盘之间选择位置，TE 按相同 StorageID 解析文件与传输成员](../figures/te-file-access.png)

图中，Worker 持有实例 S 分配的 64 MiB 空间。数据在第二块盘的文件内从 12 MiB 开始。宿主确认分配有效并保持占用，TE 根据 S 的登记信息和文件定位信息解析写入位置。

**位置换算示例。** 文件登记窗口起点为 4 MiB，授权区间从文件内 12 MiB 处开始。读取区间开头时，调用方传 `targetOffset = 0`。TE 换算出的成员内偏移为 8 MiB。

| 使用者 | 使用的位置 | 生命周期 |
| --- | --- | --- |
| 宿主与分配器 | 原始 `Extent` | 从申请成功至归还。回读、部分传输或 TE 重建不改变原记录 |
| 提供方 TE | `StorageDesc` 对应的实例登记和按需解析的文件或块成员 | 登记可跨多次对象分配。成员可按需建立，重复使用前核验身份 |
| 传输请求 | `targetId`、`extent`、区间内相对字节偏移和字节数 | 持有位置不延长授权或分配寿命。重新登记后须重新校验 |
| Transport | `FileDesc` 及本步成员内偏移 | 在执行进程中使用本地句柄或设备上下文，按后端要求换算物理访问参数 |

**部分读取。** 假设要从上述分配内偏移 `delta = 64 KiB` 处读取 8 KiB。TE 先检查子区间和登记窗口，再将有效数据起点与 `delta` 相加，减去成员起点。成员内偏移为 `8 MiB + 64 KiB`，后端实际读到文件内 `12 MiB + 64 KiB` 处。若同样的坐标描述的是块大小为 4 KiB 的 NVMe 命名空间，块后端提交起始 LBA 3088、块数 2。两种访问共用[请求准备与范围校验](../transfer_engine/详细设计.md#22-段与文件成员)。

**重新登记。** 提供方 TE 重建后重新登记仍有效的存储实例。SDK 须重新打开段并取得授权，核验新描述后才能继续访问。即便上次是 SDK 直写，原句柄也不能继续使用。原分配的有效期由分配器管理。

## 3. KV Cache 与 Spill

**从 SDK 发起 Set。** Worker 选择目标存储并保存原始分配。SDK 以 `workerSeg` 和获准的 `extent` 提交 `WRITE`。对 Worker 管理的本地文件，同机且具备文件访问权的 SDK TE 可以直接写入。跨机访问私有文件且允许代写时，Worker TE 复用中转区并执行文件写入。SDK 具备访问条件时也可通过 NVMe-oF 直写命名空间。三条路径均由 Worker 发布和回收对象，见 [Set 写入 SSD](../transfer_engine/概要设计.md#set-写入-ssd)。Worker 主动把已在内存的对象写入自己登记的 SSD 时，则使用 `LOCAL_SEGMENT`。

| 阶段 | DataSystem 和资源所有者 | 分配器与 TE |
| --- | --- | --- |
| 预留 | 选定节点、存储实例和副本策略，固定源数据 | `storage.Allocate(bytes, extent)` 在该实例内选定空间。分配失败时由 DataSystem 决定是否换位置 |
| 写入 | 保存原分配记录，核验版本、权限与有效范围，保持两端有效 | TE 解析目标，执行 `WRITE`。写入成功保证约定范围全部完成且可见 |
| 发布 | 按对象可靠性要求独立确认可选持久化，复查版本和校验结果后发布。结果不确定时保留位置并核对写入记录 | 传输完成不改变对象索引。普通写入成功不承诺掉电后可恢复 |
| 回读 | 按业务需要固定已有分配的全部或部分数据，准备 DDR 或 HBM 目标 | TE 执行 `READ`，报告逐项结果。读完只解除本次占用，原副本可以继续保留 |
| 淘汰 | 停止新访问，撤销旧授权并确认其他引用与在途操作均已结束 | 宿主向原分配器调用 `storage.Free(extent)`。TE 无权归还业务空间 |

KV Cache 可按组回读，保留 SSD 副本供后续命中。普通对象 Spill 若要移除最后一份内存副本，须先确认 SSD 副本满足该对象的可靠性要求。两者共享空间管理和传输接口，分别维护索引、版本与回收条件。跨节点池化、容量调度和数据放置归 DataSystem，单节点分配器只在自己的受管范围内工作。

## 4. 本机与远端回读

读取请求统一使用 `Request req{Request::OpCode::READ, dst, segment, delta, length}` 并设置 `req.extent`。`delta` 相对于获准区间起点。由其他 TE 提供的位置使用打开该段取得的句柄，自己登记的位置使用 `LOCAL_SEGMENT`。

- **发起端可直接访问。** 执行端通过已核验的存储描述打开文件或连接命名空间。若存储由 Worker 提供，SDK 沿用 `OpenSegment` 取得的描述。
- **仅持盘方能访问。** 持盘方核验文件并执行 I/O，再通过双方可用的内存后端传输数据。

| 场景 | 谁接触底层存储 | 可执行路径 | 必要检查 |
| --- | --- | --- | --- |
| A 读取自己的 SSD | A 的本地后端 | 支持时读入 HBM，或读取到有界 DRAM 后拷入 HBM | 文件注册、设备注册、对齐、流同步 |
| B 读取 A 的私有盘 | A 的持盘服务 | A 的宿主固定源区间，后端分片读盘，经网络写入 B 的 HBM，或在 B 使用有限中转 | A 的读盘额度、B 的接收额度、逐片完成和双方排空 |
| A、B 访问同一共享文件 | 各自的存储客户端 | B 可直接访问同一文件，无需经过 A 的进程 | 共享空间身份、文件代次、客户端权限与可达性 |
| B 访问远端块区间 | 可达该命名空间的块后端 | 通过块协议提交读取，按实际支持选择 DMA 目标 | 命名空间、逻辑块大小、对齐、目标地址域 |

切换同一位置的可行路径由 TE 完成。需要改读另一份副本或重新分配目标区间时，由 DataSystem 重新选择位置，文件布局由分配器决定。文件偏移不能直接作为另一块设备的逻辑块号。

**直达条件。** 不保留常驻 DRAM 副本、请求端无主机中转、持盘端无主机中转、无设备侧二次拷贝、设备发起 I/O 是不同约束。后端分别报告实际路径与中转字节数。部署或授权条件禁止某侧中转时，无法证明满足条件的路径必须被排除。

**对齐与短读。** 需要扩大读取范围时，实际触及的字节也要在授权内。否则使用安全路径或拒绝该项。短读、缺页、校验失败均需按项返回，不能用总字节数代替每个目标页的可用性。

## 5. 访问结束与验收

`Wait` 超时、取消受理或连接断开都不能证明访问已经结束。单项终态只解除该项的占用。宿主还要确认其他请求、视图和业务引用已经退出。释放底层资源前须排空实际 I/O，解除引用它的成员登记。无法证明访问结束时隔离受影响的范围。

| 验收范围 | 预期行为 |
| --- | --- |
| 分配独立性 | 无 TE 时仍可申请、查询和归还。不同入口不得重复承诺容量。并发预留互斥，失败不扣费，重复归还被拒绝 |
| 多盘与动态文件 | 两个目录下相同文件名、相同偏移的对象能分别读回。覆盖单对象文件与容器文件。文件被同名替换或区间复用后旧引用失效 |
| NVMe 与 NVMe-oF | 同一命名空间切换路径不改变分配。校验非零受管起点、块大小、对齐、越界与授权 |
| 登记与退出 | 未登记、错误实例、错配的资源种类和过期授权均被拒绝。TE 重建后重新登记可读取原分配。注销不释放空间 |
| 传输与回收 | 本机和跨 Worker 回读均验证字节内容、可见性、禁止中转与部分失败。异步超时保留在途范围。写入和持久化分别验收 |

具体 I/O 适配见 [SSD 与块设备](../transfer_engine/详细设计.md#62-ssd-与块设备)，仅 SSD 驻留时的跨 Worker 回读见[总体设计第 3.4 节](../概要设计.md#34-选中远端-ssd-后的回读)。
