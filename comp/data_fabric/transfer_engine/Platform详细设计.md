# Platform 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，同步插件工厂与装配约定 |
| 阶段 | P0 主机内存，P1 Ascend。CUDA 探测随相应构建组提供 |
| 前置 | [TE 总体设计](详细设计.md) · [段管理](SegmentManager详细设计.md) · [分配器描述](../allocator/BufferAllocator详细设计.md#memorydesc-与大块初始化) |

## 1. 需求背景与目标

推理框架通常只交付内存地址和长度，分配器可同时提供介质、分配设备和共享映射信息。若每个传输后端在请求路径重复探测，同一大块会产生多次平台调用，登记线程当前使用的设备还可能与实际分配设备不同。`Platform` 在本地登记阶段按需补齐缺失属性，TE 将经核验的结果与登记记录一同保存，供选路和分片复用。

| 序号 | [概要目标](概要设计.md#21-设计目标与问题映射) | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 同一登记入口支持受管和外部内存。设备归属不随登记线程改变 | P0、P1 |
| 2 | 多个入口复用同一实现 | 各后端共享一次登记的结果。持续读写时平台探测次数不增加 | P0 |
| 4 | 降低新增通道的改造成本 | CPU 环境无需加载设备运行库。设备探测独立于对应 Transport 的启动 | P0、P1 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 含义与有效期 |
| --- | --- |
| 分配事实 | 原生大块的类型、原分配设备和真实共享映射。分配方保活，TE 在本地登记中使用 |
| 探测结果 | 在本机地址域内对整个登记范围成立的属性。只有本轮调用成功时可用 |
| NUMA 提示 | 对主机字节区间的近似位置描述。跟随该代登记，供本地或远端选路 |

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
    class H,A,L,E,S,C,X,T,IX,IS,IT,IU normal
    class P focus
```

深色标出 **Platform**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

Platform 位于 TE 的本地登记路径。它接收一块内存的可用事实和缺失字段，调用所选平台的本地查询能力，提供可复用的结果。**有可用登记后，发送、接收、建链和完成查询均不再调用平台探测器。**

### 2.3 协作方职责

| 方向 | 协作方 | 交接 |
| --- | --- | --- |
| 上游 | `SegmentManager` | 校验、占位，指定缺失字段，合并结果并决定整批发布或回滚 |
| 下游 | 主机映射、拓扑信息及设备运行时 | 按当前地址域核对实际覆盖范围。探测过程不申请载荷内存或触发传输 |
| 结果使用方 | `Transport` | 从 `BufferDesc` 读取已知属性，独立核验可注册性、访问权限和设备通道。平台识别为主机内存不保证可走 SHM |
| 依赖提供方 | TE 与公共插件加载框架 | TE 按需取得并持有平台实例。分配器仅提供描述，双方无需互调 |

## 3. 典型使用场景（UseCase）

### 3.1 两种来源的内存登记

```mermaid
flowchart LR
    S["SegmentManager"] -->|外部地址或受管大块的缺失字段| P["Platform"]
    P -->|本地探测结果或错误| S
```

| 输入 | 正常结果 | 失败或信息不足 |
| --- | --- | --- |
| 分配于设备 3 的 FabricMemory，由当前设备为 7 的线程登记 | 保留 DRAM 和分配设备 3。需要亲和性时只补查 NUMA | 线程当前设备不提供分配归属证据。可靠证据确有冲突时整批拒绝 |
| 框架持有的设备张量，只给出地址、长度 | 识别整块 HBM、地址域和可取得的分配设备 | 缺少设备号时只排除依赖该信息的能力。未知内存类型或地址域不能放行 |
| 普通主机内存没有可导出共享对象 | 已知 DRAM，可核验 TCP 等独立能力 | 不发布该范围的 SHM 目标能力 |

### 3.2 后端按分片查询 NUMA 提示

```mermaid
flowchart LR
    U["UB 等内存后端"] -->|区间偏移与长度| N["已登记内存的 NUMA 提示"]
    N -->|节点编号或空值| U
```

| 操作 | 前置条件与调用 | 正常结果 | 异常处理 |
| --- | --- | --- | --- |
| 查询本地分片 | 后端按登记块内偏移调用 `BufferDesc::NumaNode` | 返回与分片重叠最多的桶对应的节点，后端可据此选择设备 | 无提示、非主机内存或范围无效时返回空，访问合法性仍须单独核验 |
| 使用对端提示 | 远端授权描述包含位置提示 | 按提供方的拓扑解释节点号，接收端无需加载对端平台插件 | 缺少提示时不得假设节点为 0。不能据此改变登记权限或原分配设备 |

### 3.3 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | Worker、独立应用 | 按来源登记 | 1、4 | [按需探测与失败回滚](#uc1-按需探测与失败回滚) | IT1、IT2 |
| UC2 | UB 等读取 NUMA 提示的后端 | 查询分片的 NUMA 位置 | 2 | [压缩与查询](#uc2-查询分片位置) | IT3 |

## 4. 方案设计

### 4.1 类图

公开成员按 [`platform.h`](../api/transfer_engine/platform/platform.h) 的声明顺序排列。图中 `+` 表示 `public`。`Platform` 是平台插件实现的抽象接口。`Probe` 为纯虚函数，`Platform` 的虚析构函数使用默认实现。`NumaHints` 由 TE 内部模块共用。

```mermaid
classDiagram
    direction TB
    class Platform {
        +~Platform()
        +Probe(const ProbeInput &input, ProbeResult &out) Status const
    }
    class NumaHints {
        +Build(uint64_t size, const std::vector~NumaRange~ &ranges) Status
        +Lookup(uint64_t offset, uint64_t bytes) std::optional~int32_t~ const
    }
```

#### 探测结果与提示的关系

```mermaid
classDiagram
    direction TB
    Platform <|.. HostPlatform
    Platform <|.. AscendPlatform
    Platform <|.. CudaPlatform
    Platform ..> ProbeInput : 只读
    Platform ..> ProbeResult : 填充
    ProbeResult *-- NumaRange
    NumaHints *-- NumaRange : 压缩后
    BufferDesc ..> NumaHints : NumaNode
    SegmentManager ..> Platform : 补查
    SegmentManager ..> NumaHints : 构建
```

主机内存的放置由宿主配置，分配器在创建时执行。探测器只负责取得原始属性，不从分配配置或 arena 推断实际位置。压缩及查询逻辑由 TE 共用，后端不依赖产生这些提示的平台实例。

### 4.2 开发视图

模块声明见 [`platform.h`](../api/transfer_engine/platform/platform.h)。

[`PlatformFactory`](../api/transfer_engine/platform/platform.h) 继承 `plugin::PluginFactory<Platform>`，接口标识为 `datasystem.platform/1`。TE 按平台实现名选择 `host`、`ascend` 或 `cuda`，调用 `factory.Create(out)` 得到 `std::unique_ptr<Platform>`。实现类无参构造，不持有本次 `ProbeInput`，不要求启动同厂商的 Transport。工厂及实例的共享范围见[创建责任](../plugin/详细设计.md#工厂签名与创建责任)。

| 源码位置 | 交付与依赖 |
| --- | --- |
| `transfer_engine/platform/platform.h` | 内部探测契约，避免公开厂商 SDK 类型 |
| `transfer_engine/platform/host/`、`ascend/`、`cuda/` | 主机和设备插件按需加载。Ascend 和 CUDA 分别受 `BUILD_ASCEND` 和 `BUILD_CUDA` 控制 |
| `transfer_engine/platform/numa_hints.cpp` | 主库内部共享算法。远端接收并读取已有桶时无需加载对端平台插件 |

### 4.3 关键交互

#### UC1 按需探测与失败回滚

```mermaid
sequenceDiagram
    participant S as SegmentManager
    participant P as Platform
    participant H as NumaHints
    participant T as Transport
    S->>S: 占位并生成 ProbeInput，离开段表锁
    opt 仍需补查
        S->>P: Probe(input, out)
        P-->>S: Status 和 ProbeResult
    end
    alt 探测失败、确有冲突或必要属性不全
        S->>S: 记录原下标，停止新增登记
        S->>T: 撤销本批已取得的注册
        S->>S: 清理确认后解除占位
    else 事实足以建立描述
        opt 有主机位置区间
            S->>H: Build(size, ranges)
        end
        S->>T: RegisterBuffer(buffer, mode, attrs)
        T-->>S: 本地能力与可发布属性
    end
```

1. 受管块先复制 `MemoryDesc::Block` 中的已知字段。场景不需要补查时直接构造描述。对外部地址按需查询所在地址域，不把首地址的类别外推到整块。
2. 只比较同一地址域、同一范围和同一编号体系的证据。平台自然取得的可靠属性与分配方记录确有冲突时，报告字段及双方值。禁止为比对已知事实增加一轮探测或逐页扫描。
3. 地址域和介质已确定后，缺少可选提示时保留未知值。缺少 SHM 证据只排除相应目标能力。`HccsFabricMem` 的必需登记仍按 [HIXL 绑定规则](HIXL详细设计.md)核验。
4. 本地 `BufferDesc::Attributes("shm")` 可向 [SHM Transport](SHM详细设计.md) 交付借用的共享 FD 和块起始偏移。用于对端发布的 `RegisterBuffer` 输出独立生成，禁止将进程内 FD 数值随快照传递。

#### UC2 查询分片位置

```mermaid
sequenceDiagram
    participant T as Transport
    participant B as BufferDesc
    participant H as NumaHints
    T->>B: NumaNode(offset, bytes)
    B->>H: Lookup(offset, bytes)
    H->>H: 检查范围并选择最大重叠桶
    H-->>B: 可选节点号
    B-->>T: 命中则按亲和性选路，未知则不设偏好
```

#### 主机内存的 NUMA 提示

TE 按大块缓存主机内存的 NUMA 分布。`BufferDesc::NumaNode(offset, bytes)` 为请求或后端分片提供近似选路提示。提示不参与范围、设备归属、访问权限和登记有效性的判断，也不改变 UB 原生登记边界或 HIXL 引擎绑定。

1. **登记时压缩。** 对每块内存，输入区间按地址有序、连续并完整覆盖该块。目标桶大小为 `max(1 MiB, ceil(块字节数 / 128))`。逐条累加完整区间，达到阈值后输出一桶，末桶保留剩余区间。每块最多 128 桶，记录各桶实际长度和位置，单一位置可直接记录。
2. **确定桶的位置。** 累计每个节点在桶内覆盖的字节数，取最多者，平票取最先出现者。未知位置保持未知。对端使用相同的压缩提示，节点编号在提供方机器的拓扑内解释。
3. **查询时按重叠长度选择。** 取与请求或分片重叠字节数最多的单个桶，平票取低地址桶，不合并多个桶中相同节点的票数。所选位置未知、区间无效或内存不在主机时返回 `std::nullopt`。

例如相邻的 900 KiB 位于节点 0、100 KiB 位于节点 1。两段合为一桶，单独查询末尾 100 KiB 仍得到节点 0。压缩能缩小段描述，代价是少数区间可能选到非本地路径。

按整除和余数计算向上取整，避免先加 127 引发溢出。编码和解码均核对区间长度、桶数与全块覆盖。没有位置数据时省略提示，不能因位置未知而伪造节点 0。

#### 初始化与退出

首次需要平台能力时 TE 取得相应插件和实例。实例创建失败时清理本次资源并报告原始错误。关闭期间停止启动新探测，等待已进入调用退出，再释放该实例借用的运行时引用。原始大块的所有权不变。

### 4.4 模块依赖图

```mermaid
flowchart LR
    S["SegmentManager"] --> I["Platform 接口"]
    I -.-> H["HostPlatform"]
    I -.-> A["AscendPlatform"]
    I -.-> C["CudaPlatform"]
    S --> N["NumaHints"]
    B["BufferDesc"] --> N
```

### 4.5 关键数据结构

**本模块的内部设计包含 8 个核心类型，5 个类、3 个结构体，无新增枚举（插件工厂另计）。** `MemoryDesc::Kind`、`MemoryDesc::SharedMapping`、`BufferDesc` 和框架工厂复用已有定义。以下布局供内部实现评审，不增加应用 API。

| 类 | 职责和持有期 |
| --- | --- |
| `Platform` | 只读探测接口，实例由 TE 持有 |
| `HostPlatform` | 取得本机映射范围和 NUMA 区间，返回有依据的共享映射信息 |
| `AscendPlatform`、`CudaPlatform` | 在相应运行时查询地址域、介质和可核实的分配设备，设备上下文限于本次探测 |
| `NumaHints` | 每份主机登记的只读压缩结果，随最后一个描述引用退出 |

```cpp
/**
 * @brief Identify the borrowed local range and the platform facts that still need verification.
 */
struct ProbeInput {
    void *addr;                         /**< Borrowed local base. */
    size_t size;                        /**< Nonzero byte count. */
    std::optional<MemoryDesc::Kind> kind;
    std::optional<int32_t> deviceId;
    std::optional<MemoryDesc::SharedMapping> shm;
    bool needDevice, needMapping, needNuma; /**< Probe only the requested properties. */
};

/**
 * @brief Describe a run of bytes with one NUMA hint or an unknown placement.
 */
struct NumaRange {
    uint64_t bytes;                     /**< Length in ascending address order. */
    std::optional<int32_t> node;        /**< Unknown is distinct from node zero. */
};

/**
 * @brief Return only the platform attributes established for the requested range.
 */
struct ProbeResult {
    std::string domain;                 /**< Local address domain, if established. */
    std::optional<MemoryDesc::Kind> kind;
    std::optional<int32_t> deviceId;
    std::optional<MemoryDesc::SharedMapping> shm;
    std::vector<NumaRange> ranges;      /**< Empty when no host hint is available. */
};
```

**并发与恢复。** `ProbeInput`、`ProbeResult` 均按调用独立存放。探测输入中缺少 `kind` 时必须判断介质。设备号和共享映射需求相互独立。返回的映射必须有明确的保活方，否则不提供。发布后只读，重新登记时产生新记录。进程重启后重新探测，不持久化旧地址或位置。

### 4.6 组件接口设计

`NumaHints` 是 TE 内部类型。`Build` 在结果发布前完成，`Lookup` 可由多个执行线程并发调用。

```cpp
/**
 * @brief Build a lookup table at registration and serve placement hints during route selection.
 */
class NumaHints {
public:
    /**
     * @brief Build the NUMA lookup table for one registered block.
     * @param[in] size Registered block length in bytes.
     * @param[in] ranges Ordered nonempty ranges covering the entire block.
     * @return K_OK on success or a validation or allocation error.
     */
    Status Build(uint64_t size, const std::vector<NumaRange> &ranges);

    /**
     * @brief Look up the NUMA hint for a validated byte range.
     * @param[in] offset Byte offset from the registered base.
     * @param[in] bytes Length of the operation in bytes.
     * @return Node of the selected bucket, or no hint.
     */
    std::optional<int32_t> Lookup(uint64_t offset, uint64_t bytes) const;

private:
    uint64_t size_ = 0;
    std::vector<NumaRange> buckets_;
};
```

`Build` 检查长度均为正且总和等于大块长度，失败时不发布部分结果。运行时 `BufferDesc::NumaNode` 对非主机内存或无提示的范围直接返回空，其余调用 `Lookup`。

## 5. 对外接口

### 5.1 调用接口

| 调用方与时机 | 接口与输入 | 输出与并发约束 |
| --- | --- | --- |
| 段管理模块，登记时按需逐块调用 | `Probe(input, out) const` 输入借用范围、已知属性和探测需求 | 返回 `Status`，成功后读取已确认的属性。不同块可并发探测，无需在每次传输时重复调用 |
| 登记结果发布前，每份有效 NUMA 范围构建一次 | `Build(size, ranges)` 接收大块字节数与有序覆盖区间 | 返回 `Status`。构建完成前不允许读取，缺失提示不能推断为节点 0 |
| 使用 NUMA 信息的后端，按实际操作区间查询 | `Lookup(offset, bytes) const` 使用相对大块起点的偏移和字节数 | 返回 `std::optional<int32_t>`。允许并发读取，空值表示无可用提示 |

`SegmentManager` 在登记阶段同步调用内部扩展接口，允许同一平台实例并发处理不同块。应用只使用 [TE 内存登记入口](详细设计.md#transferengine-公开声明)。

```cpp
/**
 * @brief Implement platform-specific probing without taking ownership of external memory.
 */
class Platform {
public:
    /**
     * @brief Release probe state after the last probe returns. The caller owns the probed ranges.
     */
    virtual ~Platform() = default;

    /**
     * @brief Probe the requested attributes of a local range without taking ownership.
     * @param[in] input Borrowed local range, known attributes and requested facts.
     * @param[out] out Confirmed attributes only, valid on success.
     * @return K_OK, K_NOT_SUPPORTED if inapplicable, or the original probe error.
     */
    virtual Status Probe(const ProbeInput &input, ProbeResult &out) const = 0;
};
```

例如，登记来自设备 3 的主机大块，只缺少 NUMA 提示时调用以下逻辑。分配方保活 `block` 指向的内存和映射。

```cpp
ProbeInput input{block.addr, block.size, block.kind, block.deviceId,
                 block.shm, false, false, true};
ProbeResult result;
auto status = platform.Probe(input, result);
```

`K_OK` 时仅合并本轮取得的事实，已有值不被空结果覆盖。`K_NOT_SUPPORTED` 表示该实现不适用，可以继续核验其他适用实现。真实查询错误保留原码，禁止静默忽略。插件按[统一导出规则](../plugin/详细设计.md#开发者扩展接口)声明，如 `DS_EXPORT_PLUGIN(PlatformFactory, "ascend", AscendPlatform)`。

### 5.2 部署与初始化参数

本模块不新增应用配置。`Config::transports` 只控制传输后端。平台插件按本地缺失信息和适用环境选择，探测 Ascend 属性无需启动 HIXL。主机和设备环境的依赖见[设备依赖与运行环境](详细设计.md#92-设备依赖与运行环境)。

### 5.3 环境变量

不新增环境变量。设备可见性和编号体系遵守所在运行时，TE 不改写宿主配置。

## 6. 约束与风险

### 6.1 约束

探测仅接受本地有效范围。远端地址由提供方解释，访问方只能读取已核验的描述。硬件登记粒度、读写权限和对象有效性均由各自责任方判定。

### 6.2 性能与资源上限

**探测位于登记路径，提示查询位于传输关键路径。** 对同一代大块，设原始区间数为 R，压缩桶数为 B。按区间顺序累计各节点字节数，使用按节点计数的表可在期望 O(R) 时间内压缩，保留 O(B) 空间。查询最多检查 128 个桶，无需平台调用、分配或远端 RPC。报告登记耗时、运行时查询次数、每块桶数和分片查询时延。比较精确采样与压缩结果时同时记录链路分布和吞吐。

### 6.3 风险与诊断

| 触发条件 | 诊断依据 | 处理与恢复 |
| --- | --- | --- |
| 地址域不明或可靠属性冲突 | 批内下标、范围长度、字段、设备编号体系 | `K_INVALID`，未发布的批次按登记契约撤销 |
| 探测器不适用或可选字段缺失 | 探测器名称、缺失字段、受影响后端 | 仅排除依赖缺失事实的能力。最终没有合法后端则登记失败 |
| 设备查询、插件加载失败 | 平台名称、原始错误、执行阶段 | 停止本次登记，保留已有批次。排除故障后由宿主重试 |
| 工作负载变化导致位置提示偏差 | 对照真实访问分布与首选路径 | 保证地址和访问校验不受影响。按新一轮登记重建提示 |

## 7. 落地步骤

| 阶段 | 端或组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | 主机探测插件 | 按登记来源补充缺失信息 | Host 平台及共享映射样本 | IT1 验证 CPU 环境独立可用，批量失败不发布 |
| P0 | NUMA 提示与段描述 | 压缩、发布与按区间读取 | 有序范围与快照编解码 | IT3 验证跨端使用提示，稳态无重复探测 |
| 设备接入 | 对应平台插件 | 绑定运行时并验证实际属性 | 目标设备及对应运行库 | IT2 通过，无需加载其他平台插件 |

## 8. 测试方案

### 8.1 单元测试（UT）

测试文件规划在主仓 `tests/ut/transfer_engine/`。按表中列出的分支和状态转换统计覆盖情况。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `platform_test.cpp` | 探测范围和属性 | 空区间、尾部溢出、可靠属性冲突、缺失可选信息和平台失败 | 非法区间拒绝，未知属性不伪造，探测失败保留原错并回滚 | 覆盖已知、缺失、无适用探测器和失败路径 |
| `numa_hints_test.cpp` | 构建与读取 | 桶内平票、跨桶平票、未知位置、非主机地址及 128 桶上限 | 桶内平票取首个节点，桶间平票取低地址桶。无提示时返回空值 | 构建上限、重叠比较和无效输入分支 |

### 8.2 集成与系统测试（IT / ST）

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 1、4 | 登记外部私有 DDR 与可导出 SHM | 在第二块注入探测失败 | 核对类型、整块覆盖与 SHM 目标能力，失败时整批回滚 |
| IT2 | UC1，目标 1、4 | 设备 3 分配、设备 7 所在线程登记 | 对比已有设备号与外部 HBM 缺少设备号的路径 | 已知设备不重复探测，原绑定不变。缺失属性只影响依赖它的路径，仍核验可独立注册的后端 |
| IT3 | UC2，目标 2 | 向对端发布相邻 900 KiB（节点 0）与 100 KiB（节点 1）的压缩提示 | 查询末段，再撤销并重新登记 | 首次末段查询得到节点 0，对端不重复探测。重新登记后读取新代次提示 |

### 8.3 性能与恢复验证

固定块大小、NUMA 分布与请求序列，分别测量受管大块和外部地址的登记成本。连续提交同一块内的对象及跨桶分片，检查稳态平台探测增量为零。并发注销与查询时，旧读者只见原快照，新读者不能复用失效登记。真实设备上按[总篇验收口径](详细设计.md#83-性能与恢复验证)对照现有路径的端到端平均时延、P99、P99.99 和 PMax。将登记阶段的探测耗时与反复命中同一登记块的查询成本分开统计。
