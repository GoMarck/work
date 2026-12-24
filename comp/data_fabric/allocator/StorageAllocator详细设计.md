# StorageAllocator 与 SSD 空间管理

Worker 通过 `StorageAllocator` 预留 SSD 空间并保留原始 `Location`。SDK 发起 `Set` 时，Worker 向 SDK 交付获准写入的区间。Worker 主动落盘时可直接使用自己持有的位置。两种场景都由 TransferEngine（TE）执行写入。**分配器决定数据在受管范围内的落点，TE 选择传输路径，DataSystem 决定副本何时发布和淘汰。**

[Allocator 概要设计](概要设计.md#43-分配器与-te-如何协作)说明分配器如何与 TE 协作。`StorageAllocator` 管理文件与块设备缓存空间。TE 的 [Storage 资源类别](../transfer_engine/概要设计.md#memory-与-storage)还包括规划中的对象存储。本文不要求 OBS、S3 等服务按文件偏移分配空间。

## 1. 单节点的分配范围

| `StorageAllocator::Type` | 一个实例管理什么 | 如何定位分配结果 |
| --- | --- | --- |
| `LOCAL_DISK` | 本节点一组缓存目录，可分布在多块 SSD 上 | 选中的根目录、具体文件实例和文件内的字节区间 |
| `NVME` | 一个或多个 NVMe 命名空间（Namespace）内的受管窗口 | 命名空间内的字节区间。通过 NVMe-oF 访问同一命名空间时沿用该位置 |

**缓存目录由一个 `StorageAllocator` 实例独占管理。** 只有该实例可以在目录中创建、命名、重命名、删除和恢复缓存文件。其他进程可以按授权打开已有文件并读写指定区间，不能自行创建、替换、截断或删除文件。独占范围限于配置的缓存目录，同一挂载盘上的其他目录可独立使用。

例如，一台 Worker 将 `/mnt/nvme0/cache` 和 `/mnt/nvme1/cache` 两个目录交给同一个 `LOCAL_DISK` 实例。业务每次只指定大小。分配器在两块盘之间分担负载，决定创建单对象文件还是从已有的容器文件中划出空间。文件数目、对象布局和选盘策略都不改变调用方式。

`NVME` 实现选择一个命名空间，在其受管窗口内分配连续区间。一个命名空间可以经多条路径访问，连接和队列由传输后端管理。**同一物理范围只能有一份有效的分配状态。** 多条路径、重复打开或在多个 TE 中登记均不能增加可用容量。不同实例独立管理的范围须互不重叠。

### 1.1 创建实例与登记

Worker 调用 `StorageAllocator::Create(type, capacity, extraArgs, out)`。工厂按 `type` 选择实现，具体实现解析 JSON 字符串，核验管理范围并取得系统生成的 `StorageID`。`capacity` 支持以下两种容量模式。

| 容量参数 | 一组本地目录 | 一组 NVMe 命名空间 |
| --- | --- | --- |
| 正数 | 全部目录合计的字节上限。例如两块盘共用 1 TiB 预算 | 所有受管窗口合计的字节上限 |
| `StorageAllocator::ALL_CAPACITY` | 使用这组目录的全部可管理容量。多个目录共享同一份可用空间时只计一次 | 合计各命名空间获准管理的容量，重复路径只计一次 |

调用方使用具名常量 `StorageAllocator::ALL_CAPACITY`，示例声明以 `0` 表示该模式。此模式只取消额外的实例容量上限，仍受受管边界、文件系统配额、预留和对齐限制。它既不扩大授权，也不预占所有空闲字节。具体申请仍以当时能否取得足够的连续空间为准。

- **本地多盘。** 例如将 Worker 字符串配置 `{"directories":["/mnt/nvme0/cache","/mnt/nvme1/cache"]}` 直接作为 `extraArgs` 传入。`LOCAL_DISK` 实现核验目录及其管理权。若其他实例仍在管理同一目录或存在重叠的管理范围，创建失败。每次分配后交付的文件位置使用 `LOCAL_FILE` 访问语义。
- **命名空间。** `NVME` 实现从专用配置取得各个命名空间及管理范围，逐项核验设备身份、容量和逻辑块大小。可通过 NVMe-oF 访问同一范围。增加可达路径不会再创建一份分配记录。

`extraArgs` 顶层须为 JSON 对象，键名由各实现定义。配置非法返回 `K_INVALID`，初始化失败时回滚并保持输出为空。字符串只在创建时解析。

**登记存储实例。** 存储提供方只使用 `StorageAllocator::Describe()` 的返回值登记存储。分配器在 `Create` 成功时已确定实例身份、管理范围和访问条件。`Describe()` 按值返回这些信息的只读快照 `StorageDesc`。Worker 调用 `workerTe.RegisterStorage(storage.Describe())`，检查登记返回的 `Status`。可选的第二个参数 `mode` 限定对端对整个实例的访问方向，默认 `AccessMode::RDWR`，也可指定 `AccessMode::RDONLY` 或 `AccessMode::WRONLY`。每个目录或命名空间窗口仍受自身访问条件约束。若还需要保存标识，可先用 `auto desc = storage.Describe()` 取得描述，再读取 `desc.Id()`。

| `StorageDesc` 中的内容 | 本地文件 | NVMe 命名空间 |
| --- | --- | --- |
| 实例身份与访问范围 | 整组缓存目录共用的 `StorageID`、存储类型和访问限制 | `StorageID`、存储类型、授权窗口和访问限制 |
| 登记条目 | 每个目录的 `entryIndex`、根目录身份、可访问映射和文件命名规则 | 每个窗口的 `entryIndex`、子系统 NQN、NSID、稳定身份、窗口起点、长度、逻辑块大小和可达路径 |

- **导出。** `Describe()` 读取已有实例信息，不新建文件或设备连接。重复导出和后续 `Allocate` 使用相同的 `StorageID`。同一份创建配置用于另一个独立实例时，须重新核验分配权并生成新标识。
- **登记。** TE 持有描述的不可变副本，调用结束后无需保留调用方的 `desc` 或引用分配器。分配器保管空间元数据。TE 拒绝同一段中指向不同资源的冲突编号，不能自行重编号。TE 结合已装配的后端判断访问能力，后端在选中后准备原生句柄。
- **寿命。** 空间申请和归还独立于登记。TE 重建后可重新登记仍有效的实例。`UnregisterStorage(desc.Id())` 解除登记，原分配仍由宿主持有。详见[段与文件成员](../transfer_engine/详细设计.md#22-段与文件成员)。

### 1.2 申请与归还

`Describe()` 无需传入输出对象。对成功创建的实例，返回的描述始终有效。调用方可复制已取得的描述。存储申请与归还均返回 `Status`，用 `Location` 记录位置。[内存申请](BufferAllocator详细设计.md#12-bufferallocator-接口)直接返回指针。分配器保留分配身份和实际占用记录。具体实现通过基类提供的受保护方法生成只读描述和分配位置。以下只列出公共接口。`Location` 描述可访问的位置和长度，偏移与长度均以字节计。

```cpp
// Read-only description of an initialized storage instance.
class StorageDesc {
public:
    /// @return The immutable ID of a successfully described instance.
    const StorageID &Id() const;

private:
    StorageDesc() = default;  // Only the allocator supplies initialized descriptors to callers.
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
    enum class Type { LOCAL_DISK, NVME };
    static constexpr uint64_t ALL_CAPACITY = 0;

    virtual ~StorageAllocator() = default;

    /// @brief Create an allocator for one managed storage scope.
    /// @param[in] type Implementation used to manage the scope.
    /// @param[in] capacity Aggregate byte limit or ALL_CAPACITY for the entire scope.
    /// @param[in] extraArgs JSON object string parsed by the selected implementation.
    /// @param[out] out Empty owner receiving the initialized allocator on success.
    /// @return K_OK on success, K_INVALID for invalid configuration, or a setup error.
    static Status Create(Type type, uint64_t capacity, const std::string &extraArgs,
                         std::unique_ptr<StorageAllocator> &out);

    /// @brief Describe the initialized storage scope without reserving space.
    /// @return A read-only descriptor with the existing storage ID and access conditions.
    virtual StorageDesc Describe() const = 0;

    /// @brief Reserve a single contiguous range in the managed scope.
    /// @param[in] size Positive number of usable bytes requested.
    /// @param[out] location Receives the reserved byte range on success.
    /// @return K_OK on success, K_INVALID for zero size or K_NO_SPACE if unavailable.
    virtual Status Allocate(uint64_t size, Location &location) = 0;

    /// @brief Return a complete allocation after all uses have ended.
    /// @param[in,out] location Original range from Allocate. Cleared only on success.
    /// @pre The owner has verified the current allocation and ended all access.
    /// @return K_OK on success or K_INVALID for an unknown or incomplete range.
    virtual Status Free(Location &location) = 0;

    /// @brief Inspect available space without reserving it.
    /// @param[out] info Consistent snapshot of this instance on success.
    /// @return K_OK on success or an error with the output unchanged.
    virtual Status GetSpaceInfo(SpaceInfo &info) const = 0;
};
```

`LOCAL_DISK` 分配区间时，可以复用分配记录中已有的容器文件，也可以创建新文件。新文件须以排他方式创建。若目标名称已存在，分配器拒绝创建，保留原文件内容，不将该文件纳入本次分配。分配成功后，执行方才能按登记的目录和命名规则打开该文件。

`NVME` 实例分配前已从管理面或可信配置取得容量、块大小和受管窗口。首次连接设备时由后端复核。

`Describe()` 返回登记所需的实例信息。`GetSpaceInfo(info)` 查询随申请和归还而变化的容量快照，内存分配器无需提供相同的统计字段。分配器在成功预留时同时更新有效分配记录和容量统计。并发申请不得交付重叠区间。失败时保持原有占用和出参不变。`freeBytes` 可以分散在不同盘或多个区间中。容量快照供调度参考，一次申请能否满足以 `Allocate` 的结果为准。

归还前，宿主按对象版本核对原始分配，撤销旧授权并确认所有使用都已结束。分配器校验所属实例和完整的在用区间，回收时一并处理对齐填充。`Free` 成功后清空调用方传入的位置。若桶内同一偏移已重新分配，前后两份位置可能逐字节相同。宿主必须在调用 `Free` 前排除旧请求，不能从四个坐标字段推断归还权。

### 1.3 Location 如何定位存储区间

`Allocate` 交付一个文件或命名空间内的连续区间。分配器生成位置，Worker 将获准访问的部分交给 SDK。存储类型从已登记的 `StorageDesc` 取得。下表与 [TransferEngine 的 C++ 声明](../transfer_engine/详细设计.md#11-transferengine-公开声明)共用同一字段顺序。

| 字段 | 本地文件（`LOCAL_FILE`） | NVMe 命名空间 |
| --- | --- | --- |
| `StorageRef ref` | 选定实例和受管目录 | 选定实例和命名空间窗口 |
| `uint64_t offset` | 相对文件起点的字节偏移 | 相对整个命名空间起点的字节偏移 |
| `uint64_t length` | 有效字节数 | 有效字节数 |
| `FileID fileId` | 目录内的非零文件编号，多个区间可以共用 | 固定为 0 |

`StorageRef` 为 `uint32_t`，由 `StorageAllocator` 编码。**所有版本都将 `formatVersion` 固定在最高 4 位。** TE 先读取 `ref >> 28`，再按对应版本解析其余 28 位。遇到不支持的版本，TE 在查表前拒绝该项。首版布局如下。

| 位 | 字段 | 首版约定 |
| --- | --- | --- |
| 31–28 | `formatVersion` | 4 位，值为 1 |
| 27–16 | `reserved` | 12 位，写入 0，读取时拒绝非零值 |
| 15–8 | `storageId` | 8 位，取值 1 至 255，0 保留。工厂统一管理进程内的实例编号，保留仍需恢复的绑定 |
| 7–0 | `entryIndex` | 8 位，取值 0 至 255。每个实例最多登记 256 个目录或命名空间窗口 |

`Describe()` 导出实例身份与编号的绑定。工厂从持久记录恢复已有编号，新建时检查冲突和容量。超出编号范围时返回错误，禁止截断或回绕。`OpenSegment` 交换获准条目的原编号和定位依据。即使接收方只能看到部分条目，也沿用原始 `entryIndex`。TE 在目标段中按实例编号和条目编号查表。不可见条目或 `fileId` 与资源类型不匹配时，TE 在提交 I/O 前拒绝该项。

例如，实例 7 的目录 1 和目录 2 都有文件 42。两个位置的 `ref` 分别为 `0x10000701` 和 `0x10000702`。后者按大端序编码为 `10 00 07 02`，其中首字节的高 4 位为版本 1，最后两个字节分别为实例编号 7 和条目编号 2。实例 8 的命名空间窗口 1 对应 `ref = 0x10000801`、`fileId = 0`。NVMe-oF 的多条路径共用同一条目。

`FileID` 为 `uint64_t`。每个受管目录从 1 开始独立递增，文件删除后编号永久停用。同一目录中的新文件使用新编号。不同目录中的文件可以同名，由 `ref` 中的实例编号和条目编号区分。单对象文件的区间可从偏移 0 开始，容器文件内的多个区间共用文件编号，以偏移和长度区分。

执行端在已登记的根目录下按命名规则和 `fileId` 定位文件。该规则以分配器独占目录为前提。若其他程序绕过分配器替换文件，仅凭 `Location` 无法识别任意同名替换。Transport 可按后端能力增加文件身份核验，发现不匹配时拒绝访问。

跨进程按 `ref`、`offset`、`length`、`fileId` 的顺序分别编码为 4、8、8、8 字节的无符号大端整数，共 28 字节。不得发送 C++ 结构体的内存镜像。TE 按段句柄核验提供方身份和登记代次。DataSystem 在业务流程中单独核验预留和对象版本。`Request.targetOffset` 始终相对本次授权区间起点。

**分配与访问的寿命。** Worker 在交付区间前持有对象版本及其原始分配。SDK 在打开段时获得的访问权限不包含归还权。撤销权限也不结束已经发出的 I/O。只有宿主确认所有使用都结束后，才能凭有效分配身份调用 `Free`。分配器不查询 SDK 或 TE 的运行状态。宿主向其他调用者交付获准子区间时，起点和长度以授权为限。跨进程描述不携带释放凭据、原生句柄或调用方的 `SegmentID`。区间复用后，即使文件和偏移不变，DataSystem 也须识别并拒绝来自旧预留的提交、重试和归还请求。

Worker 向 `workerTe` 登记存储实例。SDK 在 `OpenSegment` 时取得存储描述并确定可见范围及读写权限，在 `Create` 时取得本次分配的位置和长度。新建文件位于已开放的目录内时可复用原 `SegmentID`。`Location` 不能扩大段内已有权限。SDK 不创建同一空间的分配器，也无需重复登记存储。独立应用管理自己的空间时，将 `storage.Describe()` 返回的描述登记到本机 TE，通过 `LOCAL_SEGMENT` 访问该分配器交付的区间。详见 [NVMe-oF 直读示例](../transfer_engine/详细设计.md#nvme-of-直读示例)。

### 1.4 重启与恢复

`StorageAllocator` 自行持久化实例身份、条目与资源的绑定、各目录已预留的文件编号上限，以及分配、归还和未决记录。Worker 重启后，分配器须能在没有业务对象索引的情况下恢复空间占用。恢复流程按资源身份核对目录和命名空间。配置顺序变化不能改变已有位置的含义。

批量发号时先持久化新上限，再交付该批编号。重启后跳过未使用的预留编号。达到 `UINT64_MAX` 时禁止回绕。恢复时按持久记录核对受管目录、文件编号和已分配区间。若记录指向的文件缺失、实际布局与记录冲突、元数据缺失或未决写入无法排空，隔离相关范围。不得仅凭扫描到的文件名重新生成有效分配。

DataSystem 独立恢复对象版本与位置的映射。Worker 重新登记存储，SDK 重新打开段。只有在原分配和副本仍有效时，Worker 才能按原坐标重新授权。空间分配记录可恢复、传输完成和用户数据持久化分别验收。

## 2. 从分配位置到传输位置

![StorageAllocator 在两块盘之间选择位置，TE 按相同 StorageID 解析文件与传输成员](../figures/te-file-access.png)

图中，Worker 保留实例 S 中 64 MiB 区间的原始分配记录，写入方只取得获准访问的区间。数据在第二块盘的文件内从 12 MiB 开始。宿主确认分配有效并保持占用，TE 根据 S 的登记信息和文件定位信息解析写入位置。

**位置换算示例。** 文件登记窗口起点为 4 MiB，授权区间从文件内 12 MiB 处开始。读取区间开头时，调用方传 `targetOffset = 0`。TE 换算出的成员内偏移为 8 MiB。

| 使用者 | 使用的位置 | 生命周期 |
| --- | --- | --- |
| 宿主与分配器 | 原始 `Location` | 从申请成功至归还。回读、部分传输或 TE 重建不改变原记录 |
| 执行方 TE | 根据本地登记或打开段取得的存储描述，按需解析文件或块成员 | 成员记录可以跨区间复用，保留记录无需持续打开文件 |
| 传输请求 | `targetId`、`location`、区间内相对字节偏移和字节数 | 持有位置不延长授权或分配寿命。重新登记后须重新校验 |
| Transport | `FileDesc` 及本步成员内偏移 | 自行决定原生句柄与设备上下文的获取、复用和释放，按后端要求换算物理访问参数 |

**部分读取。** 假设要从上述分配内偏移 `delta = 64 KiB` 处读取 8 KiB。TE 先检查子区间和登记窗口，再将有效数据起点与 `delta` 相加，减去成员起点。成员内偏移为 `8 MiB + 64 KiB`，后端实际读到文件内 `12 MiB + 64 KiB` 处。若同样的坐标描述的是块大小为 4 KiB 的 NVMe 命名空间，块后端提交起始 LBA 3088、块数 2。两种访问共用[请求准备与范围校验](../transfer_engine/详细设计.md#22-段与文件成员)。

**重新登记。** 提供方 TE 重建后重新登记仍有效的存储实例。SDK 须重新打开段并取得授权，核验新描述后才能继续访问。即便上次是 SDK 直写，原句柄也不能继续使用。Worker 负责保持原分配有效并决定何时归还。`StorageAllocator` 在 `Free` 时核验原分配记录并回收空间。

## 3. KV Cache 与 Spill

**从 SDK 发起 Set。** Worker 选择目标存储并保存原始分配。SDK 以 `workerSeg` 和获准的 `location` 提交 `WRITE`。对 Worker 管理的本地文件，同机且具备文件访问权的 SDK TE 可以直接写入。跨机访问私有文件且允许代写时，Worker TE 负责申请、持有和回收中转缓冲，待网络和文件 I/O 均结束后才可复用。SDK 具备访问条件时也可通过 NVMe-oF 直写命名空间。三条路径均由 Worker 发布和回收对象，见 [Set 写入 SSD](../transfer_engine/概要设计.md#set-写入-ssd)。Worker 主动把已在内存的对象写入自己登记的 SSD 时，则使用 `LOCAL_SEGMENT`。

| 阶段 | DataSystem 和资源所有者 | 分配器与 TE |
| --- | --- | --- |
| 预留 | 选定节点、存储实例和副本策略，固定源数据 | `storage.Allocate(bytes, location)` 在该实例内选定空间。分配失败时由 DataSystem 决定是否换位置 |
| 写入 | 保存原分配记录，核验版本、权限与有效范围，保持两端有效 | TE 解析目标，执行 `WRITE`。写入成功保证约定范围全部完成且可见 |
| 发布 | 按对象可靠性要求独立确认可选持久化，复查版本和校验结果后发布。结果不确定时保留位置并核对写入记录 | 传输完成不改变对象索引。普通写入成功不承诺掉电后可恢复 |
| 回读 | 按业务需要固定已有分配的全部或部分数据，准备 DDR 或 HBM 目标 | TE 执行 `READ`，报告逐项结果。读完只解除本次占用，原副本可以继续保留 |
| 淘汰 | 停止新访问，撤销旧授权并确认其他引用与在途操作均已结束 | 宿主向原分配器调用 `storage.Free(location)`。TE 无权归还业务空间 |

KV Cache 可按组回读，保留 SSD 副本供后续命中。普通对象 Spill 若要移除最后一份内存副本，须先确认 SSD 副本满足该对象的可靠性要求。两者共享空间管理和传输接口，分别维护索引、版本与回收条件。跨节点池化、容量调度和数据放置归 DataSystem，单节点分配器只在自己的受管范围内工作。

## 4. 本机与远端回读

读取请求统一使用 `Request req{Request::OpCode::READ, dst, segment, delta, length}` 并设置 `req.location`。`delta` 相对于获准区间起点。由其他 TE 提供的位置使用打开该段取得的句柄，自己登记的位置使用 `LOCAL_SEGMENT`。

- **发起端可直接访问。** 执行端通过已核验的存储描述打开文件或连接命名空间。若存储由 Worker 提供，SDK 沿用 `OpenSegment` 取得的描述。
- **仅持盘方能访问。** 持盘方核验文件并执行 I/O，再通过双方可用的内存后端传输数据。

| 场景 | 谁接触底层存储 | 可执行路径 | 必要检查 |
| --- | --- | --- | --- |
| A 读取自己的 SSD | A 的本地后端 | 支持时读入 HBM，或读取到有界 DRAM 后拷入 HBM | 文件注册、设备注册、对齐、流同步 |
| B 读取 A 的私有盘 | A 的持盘服务 | A 的宿主固定源区间，后端分片读盘，经网络写入 B 的 HBM，或在 B 使用有限中转 | A 的读盘额度、B 的接收额度、逐片完成和双方排空 |
| A、B 访问同一共享文件 | 各自的存储客户端 | B 可直接访问同一文件，无需经过 A 的进程 | 共享空间身份、文件实例、客户端权限与可达性 |
| B 访问远端块区间 | 可达该命名空间的块后端 | 通过块协议提交读取，按实际支持选择 DMA 目标 | 命名空间、逻辑块大小、对齐、目标地址域 |

切换同一位置的可行路径由 TE 完成。需要改读另一份副本或重新分配目标区间时，由 DataSystem 重新选择位置，文件布局由分配器决定。文件偏移不能直接作为另一块设备的逻辑块号。

**直达条件。** 不保留常驻 DRAM 副本、请求端无主机中转、持盘端无主机中转、无设备侧二次拷贝、设备发起 I/O 是不同约束。后端分别报告实际路径与中转字节数。部署或授权条件禁止某侧中转时，无法证明满足条件的路径必须被排除。

**对齐与短读。** 需要扩大读取范围时，实际触及的字节也要在授权内。否则使用安全路径或拒绝该项。短读、缺页、校验失败均需按项返回，不能用总字节数代替每个目标页的可用性。

## 5. 访问结束与验收

`Wait` 超时不取消传输。等待超时、取消受理或连接断开都不能证明访问已经结束。`tasks[i].state` 仍为 `PENDING` 时须保留该项相关的缓冲和存储区间。单项终态只解除该项的占用。宿主还要确认其他请求、视图和业务引用已经退出。若 SDK 在直写中失联，Worker 继续持有原分配并隔离受影响的范围，直至确认旧写入不会再发生。

**区间归还与文件回收。** `Free` 归还一笔分配。容器中还有其他分配时，文件继续使用。最后一笔归还后，分配器按布局决定保留空文件或删除动态文件。承诺在登记期内持续可用的文件，即使为空也须保留至相关登记退出。各执行进程的 Transport 自行管理[文件与设备句柄](../transfer_engine/详细设计.md#文件与设备句柄的复用)，动态文件不保留阻碍回收的空闲引用。分配器无需跟踪哪些 SDK 打开过文件，也无需逐次通知 TE 注销。

| 验收范围 | 预期行为 |
| --- | --- |
| 容量与分配 | 分别验证正数上限和 `ALL_CAPACITY`。同一文件系统的多个目录不得重复计算可用空间。并发预留互斥，失败不扣减容量，重复归还被拒绝 |
| 目录管理权 | 第二个实例不能接管仍由原实例管理的目录。同一实例可管理多块盘上的专用目录。授权 SDK 可直接读写已有文件的获准区间 |
| 多盘与动态文件 | 两个目录下相同文件名、相同偏移的对象能分别读回。覆盖单对象文件与容器文件。同一目录创建同名文件时拒绝覆盖。删除文件后新建文件不复用旧编号。区间复用后由 DataSystem 拒绝旧预留的访问 |
| NVMe 与 NVMe-oF | 同一实例下两个命名空间的相同偏移分别读回，切换路径不改变分配。校验非零受管起点、块大小、对齐、越界与授权 |
| 重启恢复 | 不加载业务索引，颠倒两个条目的配置顺序后恢复占用和原编号。跳过已预留的文件编号。恢复记录与现有文件冲突时隔离受影响范围。DataSystem 在恢复对象映射时拒绝旧预留的迟到写入请求 |
| 登记与退出 | 两次 `Describe()` 返回同一实例标识，空闲容量不变。临时描述销毁后登记仍有效。未登记、错误实例、错配的资源种类和过期授权均被拒绝。TE 重建后重新登记可读取原分配。注销不释放空间 |
| 传输与回收 | 本机和跨 Worker 回读均验证字节内容、可见性、禁止中转与部分失败。异步超时保留在途范围。写入和持久化分别验收 |

具体 I/O 适配见 [SSD 与块设备](../transfer_engine/详细设计.md#62-ssd-与块设备)，仅 SSD 驻留时的跨 Worker 回读见[总体设计第 3.4 节](../概要设计.md#34-选中远端-ssd-后的回读)。
