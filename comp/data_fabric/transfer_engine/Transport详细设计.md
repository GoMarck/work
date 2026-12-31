# Transport 详细设计

| 属性 | 值 |
| --- | --- |
| 创建 | 2026-12-30 |
| 修改 | 2026-12-31，同步插件工厂与装配约定 |
| 阶段 | P0 主机传输与模拟后端，设备后端分项联调，实际存储路径单独验收 |
| 前置 | [TransferEngine 总体设计](详细设计.md) · [段管理](SegmentManager详细设计.md) · [传输执行](TransferExecutor详细设计.md) · [插件机制](../plugin/详细设计.md) |

## 1. 需求背景与目标

yuanrong-datasystem 的 SDK 读写、Worker 间取数和副本迁移分别处理协议选择、资源登记、建链和完成确认。新增一种协议需要修改多个业务入口。即使将协议选择集中到 TransferEngine（TE），执行器仍需判断共享内存拷贝、设备异步投递和网络收发何时完成，才能安全解除对读写区间的引用。

`Transport` 将协议差异封装在独立后端中。执行器通过 `Query` 判断操作能否执行，通过 `Submit` 确认后端已受理哪些请求，通过 `GetTransferStatus` 确认数据访问已结束。后端决定如何建立连接、拆分或合并原生任务，并为每项已受理请求提供可重复读取的终态。

下表沿用 [TE 设计目标](详细设计.md#13-设计目标与验收条件)的编号。

| 序号 | 目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 业务无需选择协议 | 相同的 `READ` 或 `WRITE` 在满足条件的后端上得到一致的数据和权限检查结果。仅选中的后端在受理后按需建链 | P0 起 |
| 2 | 多个业务入口复用同一协议实现 | SDK 和 Worker 使用同一插件。每个实例独立管理登记、批次和连接，关闭任一实例不影响其他实例的在途操作 | P0 起 |
| 3 | 统一内存和存储的读写契约 | 模拟文件或块设备与内存使用相同的提交和结果查询接口，非零偏移的读写只影响指定区间 | P0 模拟验证，实际存储单独验收 |
| 4 | 降低新增协议的接入成本 | 新增 UB 插件后，业务请求、执行器的提交与完成流程保持不变。未选择 UB 时主库无需加载 URMA | 后端联调 |

## 2. 需求边界

`Transport` 是 TE 面向协议开发者的扩展接口。每个启用的后端实例归属一个 TE，可服务多个本地范围和对端。

### 2.1 关键概念

| 概念 | 定义 |
| --- | --- |
| 登记 | 后端为一个本地资源范围准备访问条件，按授权上限导出可交换的属性。空间分配和回收由资源持有方管理 |
| 批次与请求 | TE 创建 `BatchID`。`RequestID` 为请求在原批次中的零起始下标，多次分派保持不变 |
| 后端批次 | 某一 `Transport` 实例处理该 `BatchID` 时使用的私有记录。TE 管理其创建与回收，应用无需操作 |
| 受理 | `Submit` 为每个传入下标返回受理决定。返回 `K_OK` 的项由该后端负责执行并交付终态 |
| 终态 | 后端不再访问该项的两端区间，`Completion` 记录执行结果及对目的端的影响。快照在 `FreeBatch` 前可重复读取 |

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
    class H,A,L,E,S,C,X,P,IX,IS,IT,IU normal
    class T focus
```

深色节点标识 `Transport` 在 TE 中的位置。实线表示调用或实现关系，虚线表示插件加载关系。

| 执行位置 | 后端职责 |
| --- | --- |
| 资源提供方 | 核验本地访问能力，按权限上限准备登记和导出属性。协议需要提供方参与时，依据本地登记限制访问 |
| 传输发起方 | 判断整项请求是否可执行，受理后按需建链、导入资源、投递任务，核对目的端可见性并交付终态 |
| 双方各自的实例 | 管理设备上下文、连接、任务容量和并发访问，在撤权与退出时完成本实例的清理 |

### 2.3 协作方职责

| 事项 | 责任方 | 与 Transport 的协作 |
| --- | --- | --- |
| 插件选择与生命周期 | [TransferEngine](详细设计.md#初始化与就绪) | 通过 [Plugin](../plugin/详细设计.md) 取得工厂，创建、启动和关闭后端实例 |
| 资源登记与权限 | [SegmentManager](SegmentManager详细设计.md) | 提供稳定描述和对端权限上限，组织整批登记、回滚、描述交换与撤权 |
| 请求执行与结算 | [TransferExecutor](TransferExecutor详细设计.md) | 解析和持有登记引用，选路、分组、查询进度、发起取消并归并结果 |
| 业务空间与对象生命周期 | 宿主与 [Allocator](../allocator/概要设计.md) | 宿主持有业务引用，确认访问结束后决定何时归还空间。后端只释放执行资源与原生登记 |

| 后端篇 | 原生访问与重点 | 热路径 |
| --- | --- | --- |
| [HIXL](HIXL详细设计.md) | FabricMem 设备归属、引擎绑定与连接更新 | 合并原生任务，逐项交付完成 |
| [SHM](SHM详细设计.md) | FD 交付、映射核验与复用 | 按映射偏移做一次载荷拷贝 |
| [TCP](TCP详细设计.md) | libzmq 消息收发、背压与目的端确认 | 事件循环、消息队列和载荷引用 |
| [UB](UB详细设计.md) | URMA 远端段导入、Jetty 与 JFC | 合批投递、通道复用、完成归并 |

## 3. 典型使用场景（UseCase）

以 SDK 使用 UB 将一段 DDR 数据写入 Worker 已分配的 DDR 为例。开发者接入插件后，SDK 与 Worker 各自启动 TE、登记内存。SDK 打开 Worker 的段并提交 `WRITE`。写入成功后，SDK 按业务协议通知 Worker。以下按接入、登记和传输顺序说明各调用方可观察的行为。

### 3.1 接入并启用 UB 后端

```mermaid
flowchart LR
    S["SDK 的 TE"] -->|启动与退出| A["SDK 侧 Transport"]
    D["后端开发者"] -->|实现与导出| T["UB 插件"]
    T -->|创建| A
    T -->|创建| B["Worker 侧 Transport"]
    W["Worker 的 TE"] -->|启动与退出| B
```

| 操作 | 调用方行为 | 可观察结果 |
| --- | --- | --- |
| 实现插件 | 开发者实现 [4.1 的必选操作](#41-类图)，在 `ub_transport.cpp` 中以名称 `ub` 导出工厂，启用 `BUILD_UB` 构建插件 | 交付独立的 `libtransport_ub.so`。业务侧继续使用 `Request`、`TransferAsync` 和 `Wait` |
| 启用插件 | SDK 与 Worker 的 TE 分别选中 `ub`、创建实例并调用 `Start` | 每个实例独立就绪。某个实例启动失败时，所属 TE 初始化失败并报告原始错误 |
| 退出实例 | TE 停止新的派发，调用 `Drain`。在收齐结果、释放批次和注销登记后，后台调用 `Finalize` | `Drain` 非阻塞。`Transport::Finalize` 成功后可销毁该实例，其他实例继续服务 |

### 3.2 登记两端内存并交换访问属性

```mermaid
flowchart LR
    S["SDK 的 SegmentManager"] -->|登记发送区| A["SDK 侧 Transport"]
    W["Worker 的 SegmentManager"] -->|登记接收区| B["Worker 侧 Transport"]
    B -->|返回属性| W
    S -->|打开段| W
    W -->|授权描述| S
```

| 操作 | 调用方行为 | 可观察结果 |
| --- | --- | --- |
| 登记接收区 | Worker 对本地可读写的 DDR 调用 `RegisterBuffer(buffer, Permission::WRONLY, &attrs)` | 本地访问能力不变，提供给 SDK 的凭据最多允许写入 |
| 登记发送区 | SDK 对自己的发送区调用 `RegisterBuffer`，仅本地使用时省略 `attrs` | 取得可复用的本地登记。准备中的记录由段管理模块继续推进，失败时回滚本批新增状态 |
| 打开远端段 | SDK 调用 `OpenSegment`，TE 经控制面取得 Worker 的授权描述并缓存 | SDK 可提交 `WRITE`，`READ` 因权限不足在投递前被拒绝。此阶段无数据建链、远端内存注册或原生段导入 |

### 3.3 提交写请求并确认完成

```mermaid
flowchart LR
    X["SDK 的 TransferExecutor"] -->|判断能力| T["选中的 Transport"]
    X -->|建批与提交| T
    T -->|受理结果| X
    X -->|查询进度| T
    T -->|完成快照| X
    X -->|释放批次| T
```

| 操作 | 调用方行为 | 可观察结果 |
| --- | --- | --- |
| 判断并提交 | 执行器按已解析的地址和权限调用 `Query`，首次选中该实例时调用 `AllocateBatch`，随后调用 `Submit` | 受理成功后后端按需建链并执行写入。队列满时对应项直接返回 `K_TRY_AGAIN` |
| 确认写入 | 执行器只对已受理项调用 `GetTransferStatus` | 查询成功但输出为空时继续保留引用。收到成功终态时，约定范围已对 Worker 可见，两端访问均已结束 |
| 结算与回收 | 执行器保存结果，确认无后续提交、所有终态已交接且并发访问已退出后调用 `FreeBatch` | SDK 通过 `Wait` 读取 TE 保存的结果。用户持有 `BatchID` 的时长不影响后端批次回收 |

### 3.4 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | 后端开发者、TE | 插件接入、实例启停 | 2、4 | [装配与进度](#装配与进度)、[取消、注销与停机](#取消注销与停机) | IT1 |
| UC2 | SegmentManager | 登记与权限交换 | 1、2 | [内存和文件注册](#内存和文件注册) | IT2 |
| UC3 | TransferExecutor | 提交、查询与回收 | 1、2、3 | [批次生命周期](#后端批次的创建与回收)、[逐项受理](#submit-逐项接管)、[终态判定](#gettransferstatus-读取终态) | IT3 |

## 4. 方案设计

### 4.1 类图

`datasystem::v2::Transport` 的公开接口按 [`transport.h`](../api/transfer_engine/transport/transport.h) 中的声明顺序排列。`+` 表示 `public`。两个注册接口的 `attrs` 均为可选出参。`nullptr` 表示省略导出，非空指针表示需要导出，即使输出字节串为空也有别于省略导出。派生类使用的受保护访问器见 [4.6 组件接口设计](#46-组件接口设计)。

```mermaid
classDiagram
    direction TB
    class Transport {
        +~Transport()
        +Start() Status
        +RegisterBuffer(const BufferDesc &buffer, Permission mode, Bytes *attrs) Status
        +UnregisterBuffer(const BufferDesc &buffer) Status
        +RegisterFile(const FileDesc &file, Bytes *attrs) Status
        +UnregisterFile(const FileDesc &file) Status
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
    Transport <|-- SHMTransport
    Transport <|-- TCPTransport
    Transport <|-- UBTransport
```

| 实现要求 | 公开成员 | 基类行为 |
| --- | --- | --- |
| 必须实现的 8 个纯虚函数 | `Start`、`RegisterBuffer`、`UnregisterBuffer`、`Query`、`Submit`、`GetTransferStatus`、`Drain`、`Finalize` | 由具体后端实现，`Query` 为只读方法 |
| 按能力覆盖的 3 个虚函数 | `RegisterFile`、`UnregisterFile`、`Cancel` | 默认返回 `K_NOT_SUPPORTED`。支持文件或块设备的后端成对实现登记与注销 |
| 管理批次的 2 个虚函数 | `AllocateBatch`、`FreeBatch` | 默认建批成功，释放为空操作。执行器仍保证成功建批与释放一一配对，`FreeBatch` 为 `noexcept` |
| 虚析构函数 | `~Transport` | 默认析构。已启动实例须先完成退出流程 |

<details>
<summary>展开 transport.h 完整声明、英文参数注释与默认实现</summary>

```cpp
#ifndef DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H
#define DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "datasystem/plugin/plugin_loader.h"
#include "datasystem/status.h"
#include "datasystem/transfer_engine.h"

namespace datasystem::v2 {

/** @brief Carry opaque backend attributes for a registered range or storage member. */
using Bytes = std::vector<std::byte>;
/** @brief Identify a storage member within the resolved segment. */
enum class MemberID : uint32_t {};

/**
 * @brief Expose a resolved memory registration and its effective access rights to a transport.
 */
struct BufferDesc {
    /** @brief Identify the memory medium independently of the allocator or transport. */
    enum class Kind { DRAM, HBM };
    uint64_t address, length;
    Kind kind;
    int32_t device;
    bool local, readable, writable;
    uint64_t generation;

    /**
     * @brief Resolve the NUMA hint for a subrange of this registration.
     * @param[in] offset Byte offset within this registration.
     * @param[in] bytes Number of bytes being accessed.
     * @return A host NUMA hint if available.
     */
    std::optional<int32_t> NumaNode(uint64_t offset, uint64_t bytes) const;

    /**
     * @brief Look up the published attributes of one backend without copying them.
     * @param[in] backend Registered backend name.
     * @return Borrowed metadata or nullptr if absent.
     */
    const Bytes *Attributes(const std::string &backend) const;
};

/**
 * @brief Expose a resolved storage member and its effective access rights to a transport.
 */
struct FileDesc {
    /** @brief Distinguish a file member from a block device. */
    enum class Kind { FILE, BLOCK_DEVICE };
    Kind kind;
    SegmentID segmentId;
    MemberID memberId;
    uint64_t capacity, baseOffset, alignment;
    bool local, readable, writable;
    uint64_t generation;

    /**
     * @brief Look up the published attributes of one backend without copying them.
     * @param[in] backend Registered backend name.
     * @return Borrowed metadata or nullptr if absent.
     */
    const Bytes *Attributes(const std::string &backend) const;
};

/** @brief Borrow the resolved target descriptor for the current request. */
using DescRef = std::variant<std::reference_wrapper<const BufferDesc>,
                             std::reference_wrapper<const FileDesc>>;

/**
 * @brief Report a stable result only after the backend has stopped accessing both ranges.
 */
struct Completion {
    /** @brief Describe possible changes to the destination after an operation. */
    enum class Effect { UNCHANGED, PREFIX, UNKNOWN };
    Status status;   /**< The transfer result, including the original error if any. */
    uint64_t bytes;  /**< Confirmed bytes, never greater than Request::length. */
    Effect effect;   /**< Destination effect, independent of READ or WRITE. */
};

/**
 * @brief Implement asynchronous transfers for one engine instance.
 * @note Calls may overlap. Keep exceptions inside the backend. Only Finalize waits for shutdown.
 * @note Query must work before AllocateBatch. After admission, expose stable terminal results
 *       through GetTransferStatus until the engine calls FreeBatch.
 */
class Transport {
public:
    /**
     * @brief Destroy this instance after shutdown, startup rollback or construction without Start.
     */
    virtual ~Transport() = default;

    /**
     * @brief Initialize this instance. Undo partial initialization on failure.
     * @return OK when ready, otherwise the startup error.
     */
    virtual Status Start() = 0;

    /**
     * @brief Register or reuse one local range. Never retain the output pointer.
     * @param[in] buffer Stable local range and actual local access rights.
     * @param[in] mode Maximum access granted to remote callers.
     * @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
     * @return OK if ready, K_NOT_READY while preparing, or the actual error.
     */
    virtual Status RegisterBuffer(const BufferDesc &buffer, Permission mode,
                                  Bytes *attrs = nullptr) = 0;

    /**
     * @brief Detach this buffer after all accesses through this backend have stopped.
     * @param[in] buffer Original local registration.
     * @return OK once detached, K_NOT_READY while busy, or the actual error.
     */
    virtual Status UnregisterBuffer(const BufferDesc &buffer) = 0;

    /**
     * @brief Prepare a storage member for I/O if the backend supports file registration.
     * @param[in] file Resolved storage member and effective rights.
     * @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
     * @return OK if ready, K_NOT_READY while preparing, or the actual error.
     * @note The default implementation returns K_NOT_SUPPORTED.
     */
    virtual Status RegisterFile(const FileDesc &file, Bytes *attrs = nullptr)
    {
        (void)file;
        (void)attrs;
        return Status(K_NOT_SUPPORTED, "File registration is unsupported");
    }

    /**
     * @brief Detach a registered storage member without releasing its space.
     * @param[in] file Original member registration. Preserve the data and space.
     * @return OK once detached, K_NOT_READY while busy, or the actual error.
     * @note The default implementation returns K_NOT_SUPPORTED.
     */
    virtual Status UnregisterFile(const FileDesc &file)
    {
        (void)file;
        return Status(K_NOT_SUPPORTED, "File unregistration is unsupported");
    }

    /**
     * @brief Test the entire range without registering, connecting, reserving or issuing I/O.
     * @param[in] batchId Engine batch. No private batch state is required.
     * @param[in] id Original request index.
     * @return OK if eligible, K_NOT_SUPPORTED if ineligible, or a specific error.
     */
    virtual Status Query(const BatchID &batchId, RequestID id) const = 0;

    /**
     * @brief Prepare bookkeeping before the first submission to this instance.
     * @param[in] batchId Engine batch, unique for the lifetime of the call sequence.
     * @param[in] requestCount Size of the original batch, not a capacity reservation.
     * @return OK if ready. On failure, undo partial work. No FreeBatch will follow.
     */
    virtual Status AllocateBatch(const BatchID &batchId, size_t requestCount)
    {
        (void)batchId;
        (void)requestCount;
        return Status::OK();
    }

    /**
     * @brief Decide admission without waiting for connections, device progress or queue space.
     * @param[in] batchId Prepared batch. Subsequent submissions may add new IDs.
     * @param[in] ids Distinct original indices assigned to this instance for this call.
     * @param[out] accepted One decision per input, in input order. OK transfers responsibility.
     * @return OK for a complete decision vector. A call error means none were accepted
     *         by this call and accepted is empty. Previous calls are unaffected.
     */
    virtual Status Submit(const BatchID &batchId, const std::vector<RequestID> &ids,
                          std::vector<Status> &accepted) = 0;

    /**
     * @brief Read a snapshot without waiting for completion or consuming the result.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @param[out] out Empty if pending or on query error. Otherwise a stable final result.
     * @return OK for a valid snapshot, including pending or a failed transfer.
     *         A query error never proves that data access has stopped.
     */
    virtual Status GetTransferStatus(const BatchID &batchId, RequestID id,
                                     std::optional<Completion> &out) = 0;

    /**
     * @brief Request cancellation of one accepted item without disrupting other requests.
     * @param[in] batchId Prepared batch.
     * @param[in] id Original index accepted by this instance.
     * @return OK acknowledges intent only. Query the actual result separately.
     * @note Return K_NOT_SUPPORTED if the backend cannot stop this request independently.
     */
    virtual Status Cancel(const BatchID &batchId, RequestID id)
    {
        (void)batchId;
        (void)id;
        return Status(K_NOT_SUPPORTED, "Individual cancellation is unsupported");
    }

    /**
     * @brief Release private bookkeeping after all results are collected and calls have left.
     * @param[in] batchId Batch successfully prepared on this instance.
     * @note The engine drops the private data after this hook, even for an empty batch.
     */
    virtual void FreeBatch(const BatchID &batchId) noexcept
    {
        (void)batchId;
    }

    /**
     * @brief Stop admitting new work. Keep progress, status, cancellation and cleanup available.
     * @return OK once draining has started, otherwise the actual error.
     */
    virtual Status Drain() = 0;

    /**
     * @brief Join workers and callbacks after all batch and registration cleanup.
     * @return OK if safe to destroy, otherwise the shutdown error.
     */
    virtual Status Finalize() = 0;

protected:
    /**
     * @brief Borrow the original request and its resolved descriptors without repeating lookup.
     * @param[in] batchId Batch currently being queried or submitted.
     * @param[in] id Original index assigned to this call.
     * @return Borrowed request, optional local registration and required target descriptor.
     * @note Unregistered host memory has no local descriptor. Query must not retain borrowed references.
     */
    static std::tuple<const Request &, const BufferDesc *, DescRef>
    GetRequest(const BatchID &batchId, RequestID id);

    /**
     * @brief Read the absolute deadline assigned by the engine to one request.
     * @param[in] batchId Batch currently being submitted.
     * @param[in] id Original index assigned to this call.
     * @return Local monotonic cutoff fixed at admission. max() means unlimited.
     */
    static std::chrono::steady_clock::time_point GetDeadline(const BatchID &batchId, RequestID id);

    /**
     * @brief Attach backend-specific state to this instance during AllocateBatch.
     * @tparam T Private state type shared by the batch operations of this backend.
     * @param[in] batchId Batch currently being allocated.
     * @param[in] data Non-null private state. Install once with one type per implementation.
     * @note The engine drops its reference after FreeBatch returns. Do not create a strong cycle with batchId.
     */
    template <class T>
    void SetBatchData(const BatchID &batchId, std::shared_ptr<T> data)
    {
        Install(batchId, std::move(data));
    }

    /**
     * @brief Borrow this instance's batch state after successful allocation.
     * @tparam T Exact type installed by SetBatchData for this backend.
     * @param[in] batchId Prepared batch, still valid during FreeBatch.
     * @return Borrowed state of the exact installed type. Never use in Query.
     * @pre SetBatchData has succeeded. Do not retain the reference beyond FreeBatch.
     */
    template <class T>
    T &GetBatchData(const BatchID &batchId) const
    {
        return *static_cast<T *>(Lookup(batchId));
    }

private:
    friend class ::datasystem::v2::TransferEngine;
    // One dense index per engine-owned instance. Data lives only in the execution record.
    size_t slot_ = static_cast<size_t>(-1);
    void Install(const BatchID &, std::shared_ptr<void>);
    void *Lookup(const BatchID &) const;
};

/**
 * @brief Mark a transport as a candidate for automatic discovery by the engine.
 * @return The discovery rule for an unconditional candidate.
 */
constexpr plugin::Metadata Auto()
{
    return {1, {1}};
}

/**
 * @brief Limit automatic selection to hosts with a matching device path.
 * @tparam N Pattern size including its terminator.
 * @param[in] pattern Nonempty device pattern with at most 127 payload bytes.
 * @return The discovery rule consumed by the engine before loading this transport.
 */
template<size_t N>
constexpr plugin::Metadata AutoIfDevice(const char (&pattern)[N])
{
    static_assert(N >= 2 && N <= sizeof(plugin::Metadata::data), "Invalid device pattern length");
    plugin::Metadata rule{static_cast<unsigned char>(N), {2}};
    for (size_t i = 0; i + 1 < N; ++i) {
        rule.data[i + 1] = static_cast<unsigned char>(pattern[i]);
    }
    return rule;
}

/**
 * @brief Construct a transport from its private JSON configuration. The engine calls Start separately.
 */
struct TransportFactory : plugin::PluginFactory<Transport, const std::string &> {
    static constexpr char id[] = "datasystem.transport/1";
};

} // namespace datasystem::v2

#endif  // DATASYSTEM_TRANSFER_ENGINE_TRANSPORT_TRANSPORT_H
```

</details>

### 4.2 开发视图

下列路径相对 `yuanrong-datasystem/`。`transport.h` 随子工程源码提供，应用侧仅依赖安装在 `include/datasystem/` 的公开头文件。

```text
├── include/datasystem/transfer_engine.h   应用接口、Request、BatchID、RequestID 和 Permission
├── transfer_engine/
│   ├── core/                              实例装配、批次访问器和执行记录
│   └── transport/
│       ├── transport.h                    协议扩展接口、资源描述、完成快照与工厂
│       ├── ub/ub_transport.{h,cpp}         URMA 登记、投递与完成归并
│       ├── hixl/hixl_transport.{h,cpp}     引擎绑定、异步组与结果分发
│       ├── shm/shm_transport.{h,cpp}       共享映射与载荷拷贝
│       └── tcp/tcp_transport.{h,cpp}       消息收发与目的端确认
└── tests/
    ├── ut/transfer_engine/                基类契约与各后端单元测试
    └── st/transfer_engine/                多实例、跨进程与故障恢复验证
```

`Auto` 和 `AutoIfDevice` 是 TE 所属的编译期辅助函数，仅在导出声明中生成[发现信息](../plugin/详细设计.md#构建记录与主库索引)。同一实现的编译规则无需重复声明设备条件。

`TransportFactory` 继承 `plugin::PluginFactory<Transport, const std::string &>`，接口标识为 `datasystem.transport/1`。例如，UB 在实现文件中通过 `DS_EXPORT_PLUGIN(TransportFactory, "ub", UBTransport, AutoIfDevice("/dev/uburma/*"))` 导出工厂。TE 通过同一实现名匹配配置、工厂和已登记属性。设备库由相应插件链接。参见 [UB 开发视图](UB详细设计.md#42-开发视图)、[插件定义与导出](../plugin/详细设计.md#开发者扩展接口)和[依赖与链接边界](详细设计.md#91-基础依赖与链接边界)。

### 4.3 关键交互

#### UC1 创建、启动与退出

```mermaid
sequenceDiagram
    participant E as TransferEngine
    participant F as TransportFactory
    participant T as Transport
    participant X as TransferExecutor
    participant S as SegmentManager
    E->>F: Create(configJson, out)
    F-->>E: 返回独立实例或创建错误
    opt 创建成功
        E->>T: Start()
        alt 启动失败
            T->>T: 撤销本实例已取得的资源
            T-->>E: 原始错误
            E->>E: 逆序清理本轮已启动实例
        else 启动成功
            T-->>E: K_OK
            Note over E,S: 运行期间执行 UC2 和 UC3
            E->>T: Drain()
            T-->>E: K_OK，停止接受新工作
            loop 尚有未交付终态
                X->>T: GetTransferStatus(batchId, id, out)
                T-->>X: 返回快照或查询错误
            end
            X->>T: 对剩余已建批记录逐一调用 FreeBatch
            E->>S: 撤权并注销剩余登记
            S->>T: UnregisterBuffer 或 UnregisterFile
            E->>T: 后台调用 Finalize()
            T-->>E: K_OK 可销毁，失败则隔离并上报
        end
    end
```

`TransferEngine::Finalize()` 向宿主非阻塞返回，`Transport::Finalize()` 在 TE 的后台线程中阻塞等待本实例的线程与回调退出。`Drain` 成功后，执行器继续查询未决项，确认全部访问结束后才能注销登记。失败时按 [6.3 风险与诊断](#63-风险与诊断)保留尚未安全释放的资源。

#### UC2 本地登记与远端描述获取

```mermaid
sequenceDiagram
    participant S as Worker 的 SegmentManager
    participant T as Worker 的 Transport
    participant D as 本地运行时
    participant C as SDK 的 SegmentManager
    S->>T: RegisterBuffer(buffer, mode, attrs)
    T->>D: 核验权限，取得或复用本地注册
    alt 已就绪
        T-->>S: K_OK，返回允许导出的 attrs
        C->>S: 经控制面获取授权段描述
        S-->>C: 授权区间、代次与可导出属性
        C->>C: 核验并缓存远端 BufferDesc
    else 正在准备
        T-->>S: K_NOT_READY
        S->>T: 以原描述和相同权限继续准备
    else 原生注册失败
        T-->>S: 回滚本次新增状态，返回原始错误
        S->>S: 协调整批回滚，不发布部分结果
    end
```

SDK 的本地发送区由自己的 TE 按相同规则登记。对端描述仅作为 `GetRequest` 返回的目标引用。首次访问某块远端内存时，UB 按 [`BufferDesc` 粒度导入](UB详细设计.md#远端内存段的按需导入)，同一代次的后续访问可复用导入句柄。

#### UC3 选路、受理、完成与批次释放

```mermaid
sequenceDiagram
    participant X as TransferExecutor
    participant T as Transport
    participant D as 原生运行时
    X->>T: Query(batchId, id)
    T->>T: GetRequest，核验整个范围
    T-->>X: 返回能力判断
    opt 选中该后端
        opt 本批首次使用该实例
            X->>T: AllocateBatch(batchId, requestCount)
            T-->>X: 成功或建批错误
        end
        alt 建批失败
            X->>X: 保留错误，不调用 Submit 或 FreeBatch
        else 批次可用
            X->>T: Submit(batchId, ids, accepted)
            T->>T: 关联受理项与原下标，保存截止点
            T-->>X: 调用状态及逐项受理结果
            opt 存在受理项
                par 后端推进原生任务
                    T->>D: 按需建链、导入与投递
                    D-->>T: 原生完成
                    T->>T: 核验可见性，发布 Completion
                and 执行器查询进度
                    loop 仅查询已受理且尚未结算的项
                        X->>T: GetTransferStatus(batchId, id, out)
                        T-->>X: 在途、终态或查询错误
                    end
                end
            end
            Note over X,T: 无后续提交，终态已收齐，相关调用已退出
            X->>T: FreeBatch(batchId)
        end
    end
```

序列图展示一次异步投递。执行器可在原生操作完成前查询，后端也可在 `Submit` 返回前完成短操作。后端须先建立受理项与原下标的关联，再允许原生完成事件到达。执行器仅在收到受理决定后查询对应项。对同一批次的追加提交复用已初始化的私有记录。

| 失败位置 | 可观察状态 | 执行器处理 |
| --- | --- | --- |
| 能力检查 | `Query` 返回 `K_NOT_SUPPORTED` | 排除该候选，不为本次尝试建批 |
| 建批 | `AllocateBatch` 失败 | 本批不再向该实例提交，该实例负责回滚初始化 |
| 提交 | 调用失败或某项被拒绝 | 按[受理结果](#submit-逐项接管)处理。已成功建批的实例仍须配对释放 |
| 进度查询 | 调用失败，`out` 为空 | 保留在途引用并诊断，不能用查询错误替代传输结果 |
| 已受理操作执行失败 | 查询成功，`out->status` 为错误 | 依据错误和目的端影响判断是否满足[安全回退条件](TransferExecutor详细设计.md#建链失败后的自动回退) |

### 4.4 模块依赖图

```mermaid
flowchart LR
    E["TransferEngine"] -->|加载| F["TransportFactory"]
    F -->|创建| T["Transport 实例"]
    E -->|启动与退出| T
    S["SegmentManager"] -->|授权范围与登记| T
    X["TransferExecutor"] -->|分派与查询| T
    X -->|持有| B["批次执行记录"]
    T -->|受保护访问器| B
    T -->|原生调用| D["运行库或系统接口"]
```

后端只访问本实例的私有记录和本次分派的请求。协议实现之间不相互调用。设备库类型限于对应插件，主库和 Python 扩展均不直接链接这些设备库。

### 4.5 关键数据结构

[`transport.h`](../api/transfer_engine/transport/transport.h) 定义基类 `Transport`、工厂 `TransportFactory`、三个数据结构、四个枚举和两个类型别名。`Request`、`BatchID`、`RequestID`、`SegmentID` 和 `Permission` 沿用 [TE 公开声明](详细设计.md#transferengine-公开声明)。

#### Transport 与 TransportFactory

| 成员 | 类型 | 所有权和并发约束 |
| --- | --- | --- |
| `TransportFactory::id` | `static constexpr auto` | 接口标识为 `datasystem.transport/1`。进程内可复用工厂，每次创建独立实例 |
| `Transport::slot_` | `size_t` | TE 在装配时为本实例分配的稠密下标，初始化前为 `static_cast<size_t>(-1)`。运行期间只读，指向各批次中属于该实例的槽位 |

TE 持有实例。实例拥有本后端的原生登记、连接、队列和工作线程。每个批次的私有记录由[批次执行记录](TransferExecutor详细设计.md#通过-batchid-取得登记和结果)持有，后端同步同一记录上的并发操作。实例重建后须重新登记与建链。

#### BufferDesc

`SegmentManager` 管理已解析的内存范围。后端只读借用，登记代次更新时发布新记录，正在使用旧记录的操作持有原版本至访问结束。

| 字段或方法 | 类型或返回值 | 语义 |
| --- | --- | --- |
| `address`、`length` | `uint64_t` | 起始地址和可见长度，单位为字节。远端地址只在相应发布地址域内有效 |
| `kind` | `BufferDesc::Kind` | `DRAM` 或 `HBM`，FabricMemory 属于主机内存 |
| `device` | `int32_t` | 关联设备编号，无关联设备时为 `-1` |
| `local` | `bool` | 描述是否属于本执行端的本地内存。只向后端登记本地内存 |
| `readable`、`writable` | `bool` | 本地记录反映实际访问能力，远端记录反映 `OpenSegment` 确认的权限 |
| `generation` | `uint64_t` | 登记或授权版本，与实例和地址域共同判断缓存是否有效 |
| `NumaNode(offset, bytes) const` | `std::optional<int32_t>` | 对登记内子区间获取 [NUMA 提示](Platform详细设计.md#主机内存的-numa-提示)。跨节点取重叠最多的桶，位置未知、范围无效或非主机内存时返回空 |
| `Attributes(backend) const` | `const Bytes *` | 借用指定后端的属性，缺失时返回 `nullptr`。返回值的有效期与所属描述一致 |

#### FileDesc

TE 针对获准访问的文件或块设备成员建立描述。同一登记代次和授权范围内的多个区间可共用描述。持盘方管理业务空间，后端独立维护原生句柄及其并发引用。

| 字段或方法 | 类型或返回值 | 语义 |
| --- | --- | --- |
| `kind` | `FileDesc::Kind` | `FILE` 包括独立文件和容器文件，`BLOCK_DEVICE` 包括 NVMe 命名空间 |
| `segmentId` | `SegmentID` | 当前 TE 内的段引用 |
| `memberId` | `MemberID` | 段内成员标识，强类型枚举的底层类型为 `uint32_t`。仅在本实例使用，跨进程的文件编号来自 `Location::File::fileId` |
| `capacity`、`baseOffset`、`alignment` | `uint64_t` | 允许寻址的长度、底层文件或设备内的起点和基础对齐，单位均为字节。后端在 `Query` 中核验附加约束 |
| `local` | `bool` | 执行端能否直接访问该成员。本机可打开的共享文件、可直连的远端命名空间也可为真 |
| `readable`、`writable` | `bool` | 本次授权允许的读写方向 |
| `generation` | `uint64_t` | 成员登记或授权代次。结合发布实例、成员身份与范围校验复用条件 |
| `Attributes(backend) const` | `const Bytes *` | 借用该实现的访问属性，缺失时返回 `nullptr`。禁止用对端文件描述符数值作为本地句柄 |

#### Bytes 与 DescRef

`Bytes` 为 `std::vector<std::byte>`。本地属性可以包含分配来源或设备上下文。注册时输出的 `attrs` 仅包含允许发布的访问属性。后端不得直接序列化本地属性或跨进程传递私有句柄。

`DescRef` 为 `std::variant<std::reference_wrapper<const BufferDesc>, std::reference_wrapper<const FileDesc>>`，只引用目标授权记录，不转移所有权。`GetRequest` 分别返回请求、可空的本地登记指针和必有的目标引用。只有未登记的普通发起方 DDR 可缺少本地登记。

#### Completion

每个已受理的原下标对应一份稳定的完成快照。后端先填充字段再发布就绪状态，确保并发查询只能观察到完整的快照。首次交付后可回收执行额度，快照保留至 `FreeBatch`。TE 保存独立的结算结果供 `Wait` 使用。

| 字段 | 类型 | 语义 |
| --- | --- | --- |
| `status` | `Status` | 当前项的传输结果，保留原始错误。查询调用本身的结果由 `GetTransferStatus` 返回 |
| `bytes` | `uint64_t` | 已确认的字节数，上限为 `Request::length`，无法确认时为 0 |
| `effect` | `Completion::Effect` | 目的端未改变（`UNCHANGED`）、已写入确定的连续前缀（`PREFIX`）或影响范围不确定（`UNKNOWN`）。`READ` 的目的端为发起方缓冲，`WRITE` 的目的端为目标区间 |

### 4.6 组件接口设计

基类向派生类提供四个 `protected` 访问器。执行器预先解析资源并固定请求记录，后端按原下标读取，无需重复查询地址索引。

| 调用 | 访问对象 | 调用条件 |
| --- | --- | --- |
| `GetRequest(batchId, id)` | 原始请求引用、可空的本地登记指针和目标描述引用 | 从 `Query` 起可用。未登记普通 DDR 的本地登记指针为空，`Request::source` 仍是载荷地址。未接管项不可留存引用 |
| `GetDeadline(batchId, id)` | 本进程单调时钟截止点 | 建链和投递共用。原生接口要求相对时间时按当前时刻折算，跨进程仅传递剩余时长 |
| `SetBatchData<T>(batchId, data)` | 将私有状态安装到本实例的槽位 | 仅在本实例的 `AllocateBatch` 中安装一次。无需私有数据时可使用默认实现 |
| `GetBatchData<T>(batchId)` | 借用已安装的同类型状态 | 建批成功后至 `FreeBatch` 清理期间。`Query` 可能早于建批，不能读取该槽 |

`GetRequest` 和 `GetDeadline` 为静态方法，分别返回 `std::tuple<const Request &, const BufferDesc *, DescRef>` 和 `std::chrono::steady_clock::time_point`。截止点为 `time_point::max()` 时表示不限时。`SetBatchData<T>` 接收非空 `std::shared_ptr<T>`，`GetBatchData<T>` 返回借用的 `T &`，读写必须使用同一类型。

#### 资源描述、位置和有效期

`Query` 和 `Submit` 读取同一版本的请求及其登记。`Submit` 通过本次分派的 `ids[j]` 取得原请求下标。

```cpp
auto [req, source, target] = GetRequest(batchId, ids[j]);
```

`req` 为 `const Request &`，`source` 为本地登记指针，`target` 为目标授权记录的 `DescRef`。通过 `std::reference_wrapper::get()` 取得目标描述。`READ` 要求目标可读、发起方缓冲可写，`WRITE` 要求发起方缓冲可读、目标可写。

| 对象 | 持有者 | 有效期与访问约束 |
| --- | --- | --- |
| 请求及输入输出容器 | TE | 后端在 `Submit` 返回前保存异步执行所需字段，不保留请求引用。仅参与 `Query` 的后端在返回时结束借用 |
| 本地登记 | SegmentManager | 从进入准备状态或登记成功起，保持记录地址和依赖稳定，直至完成注销或准备失败且已回滚 |
| 远端授权描述 | SegmentManager 与执行器 | 刷新时发布新版本，已受理项持有原版本至终态。撤权限制新访问，既有访问仍须排空 |
| 请求涉及的业务空间 | 宿主 | 提交前固定原分配，仅授权相应对象范围。未登记的 DDR 也须保持有效，后端不得跨请求缓存其地址。Worker 根据业务引用决定何时调用 `Free` |
| 原生句柄 | 具体后端 | 按实例、资源身份与代次核验复用条件。跨进程重新构造记录，禁止以裸地址、句柄数值或单独的 `MemberID` 识别资源 |

**地址和偏移。** 后端在实际投递前复核范围和授权。物理登记可覆盖更大范围，扩读或读改写超出授权时须另行取得许可。换算相对偏移前先检查起点下界。

| 位置 | 相对偏移 | 执行时使用的位置 |
| --- | --- | --- |
| 已登记的发起方内存 | `uintptr_t(req.source) - source->address` | 直接使用发起方地址，或相对真实设备注册基址换算 |
| 目标内存 | `req.targetOffset - remote.address` | 单边传输使用发布地址，SHM 使用本地映射基址与块内偏移 |
| 目标文件或设备 | `req.targetOffset - file.baseOffset` | 文件内绝对偏移为 `req.targetOffset`，块设备按原生粒度换算 |

两端分别检查 `req.length > 0`、`offset <= size` 和 `req.length <= size - offset`。这里的 `size` 为 `BufferDesc::length` 或 `FileDesc::capacity`。同时检查授权子区间、地址加法溢出、对齐和原生参数宽度。

#### 批次私有记录

执行器在提交前固定实例槽数组的容量，首次为某实例成功建批后，后续提交复用该槽。批次记录持有插件私有对象，插件不得反向强持有 `BatchID`。当私有资源可以随槽析构时，`FreeBatch` 可沿用默认空实现。

以下示例展示 UB 在建批阶段安装 [`UbBatch`](UB详细设计.md#45-关键数据结构)。

```cpp
/**
 * @brief Install the per-batch UB state shared by subsequent submissions.
 * @param[in] batchId Engine batch assigned to this backend.
 * @param[in] requestCount Upper bound on original request indices.
 * @return OK once the private record is installed.
 */
Status UBTransport::AllocateBatch(const BatchID &batchId, size_t requestCount)
{
    try {
        SetBatchData(batchId, std::make_shared<UbBatch>(requestCount));
        return Status::OK();
    } catch (const std::bad_alloc &) {
        return Status(K_OUT_OF_MEMORY, "Cannot allocate UB batch records");
    }
}
```

`Submit`、`GetTransferStatus` 和 `FreeBatch` 中可以通过 `auto &batch = GetBatchData<UbBatch>(batchId);` 取得该实例的记录。`Query` 只依赖已有请求和资源描述。插件私有批次随执行结束回收。用户可继续通过 `BatchID` 查询 TE 已保存的结果。

#### 任务容量与结果交付

每个 Transport 自行确定可接管的任务数量、记录存放方式和设备队列大小。TE 不查询、预留或归还这些额度。`Query` 只判断可行性，`Submit` 的逐项结果决定是否接管。

| 阶段 | Transport 的责任 |
| --- | --- |
| `Submit` 接管 | 确保该项最终有空间保存一条完成记录。容量不足时仅拒绝新项，按[提交队列已满](TransferExecutor详细设计.md#提交队列已满)返回 `K_TRY_AGAIN` |
| 设备执行结束，终态尚未交付 | 任务仍占用后端容量，继续保留结果。硬件队列槽可按设备规则提前释放。后端可直接复用任务记录保存终态 |
| 首次成功向 TE 交付终态 | 对该项只归还一次执行额度。轻量终态仍可重复读取，直至 `FreeBatch`。查询失败或仅查到在途时继续保留任务 |

设备队列、已接管任务的容量和批次记录分别计量。插件限制批次记录的总内存，避免大量慢批次留存无界状态。若同批的 HIXL 仍在执行，已经安全完成的 UB 可以先归还通道和设备资源。UB 首次向 TE 成功交付结果后即可归还其任务额度，用户稍后读取结果不影响后续提交。

## 5. 对外接口

### 5.1 调用接口

`Transport` 面向 TE 内部调用方和后端开发者。应用使用 [TE 公开接口](详细设计.md#transferengine-公开声明)。下表中的频率以一个后端实例为单位，完整 C++ 签名见 [4.1 类图与声明](#41-类图)。

| 接口 | 调用方 | 频率 | 说明 |
| --- | --- | --- | --- |
| `Start` | TE | 创建后一次 | 成功后允许登记与调度，失败时回滚已取得的实例资源 |
| `RegisterBuffer`、`RegisterFile` | SegmentManager | 按本地范围或成员，允许幂等重入 | 准备资源，按需输出可导出属性 |
| `UnregisterBuffer`、`UnregisterFile` | SegmentManager | 按原登记撤销，未就绪可重试 | 解除后端访问能力，保留业务数据与空间 |
| `Query` | TransferExecutor | 每个候选请求 | 只读判定完整区间的可执行性 |
| `AllocateBatch` | TransferExecutor | 每批首次选中本实例时一次 | 按原请求总数准备私有记录 |
| `Submit` | TransferExecutor | 每组原下标一次，允许追加 | 非阻塞返回调用状态与逐项受理决定 |
| `GetTransferStatus` | TransferExecutor | 每个受理项可多次查询 | 读取在途状态或稳定终态，不消费结果 |
| `Cancel` | TransferExecutor | 按需 | 提交取消意图，仍须等候终态 |
| `FreeBatch` | TransferExecutor | 每次成功建批对应一次 | 释放私有记录，不阻塞，不抛异常 |
| `Drain` | TE | 实例退出时 | 停止新增工作，继续推进在途项 |
| `Finalize` | TE 后台线程 | 排空与注销完成后一次 | 阻塞等待线程与回调退出，成功后才可销毁实例 |

**批次调用示例。** 在 UC3 中，若原批次有 5 项，执行器将原下标 0、2、4 分配给 UB，`accepted` 的索引对应本次传入的 `ids` 的位置。

| 调用次序 | 示例输入和输出 | 执行器动作 |
| --- | --- | --- |
| 1 | `Query(b, 0)`、`Query(b, 2)`、`Query(b, 4)` 可行。`AllocateBatch(b, 5)` 成功 | 5 是原请求总数，每个后端实例独立建批 |
| 2 | `Submit(b, {0, 2, 4}, accepted)` 成功，逐项状态为 `K_OK, K_TRY_AGAIN, K_OK` | 结算下标 2 的队列拒绝，只推进 0、4 |
| 3 | `GetTransferStatus(b, 4, out)` 成功且有值，0 仍无结果 | 接收 4 的执行结果，保留 0 的访问引用。查询成功和执行成功分别判断 |
| 4 | 下标 0 已终结，无后续投递，相关并发访问均已退出 | `FreeBatch(b)` 恰好一次。用户仍可从 TE 的记录读取结果 |

示例以数字简写强类型 `RequestID`。`accepted[1]` 对应原下标 2，调用方仍按原下标读取结果。

### 5.2 部署与初始化参数

| 参数名 | 类型 | 默认值 | 校验与生效时机 |
| --- | --- | --- | --- |
| `TransferEngine::Config::transports` | `std::map<std::string, std::string>` | 空映射 | TE 初始化时执行[后端选择](详细设计.md#传输后端的选择与启动)。空映射按内置索引自动发现，非空时仅启用所列实现 |
| `TransportFactory::Create` 的 `configJson` | `const std::string &` | 由 TE 传入，工厂无默认实参 | 单个后端的 JSON 对象文本。TE 校验结构和实现名，后端校验私有参数。启动失败保留原错误，不静默替换后端 |

插件与主库须匹配接口版本和 ABI。HIXL 的 HCCS、RoCE、UBoE 等链路由同一插件管理。未选中插件的设备依赖无需加载。

### 5.3 环境变量

基类不定义环境变量。运行库与设备环境要求分别见 [UB](UB详细设计.md)、[HIXL](HIXL详细设计.md)、[SHM](SHM详细设计.md) 和 [TCP](TCP详细设计.md) 的第 5 章。

### 5.4 Transport 接口契约

[`transport.h`](../api/transfer_engine/transport/transport.h) 定义接口、参数方向和默认行为。除 `FreeBatch` 外，13 个公开操作均以 `datasystem::Status` 返回调用结果。后端保留原始错误与失败阶段，不允许异常越过插件边界。`Submit` 的返回值、`accepted[j]` 和 `Completion::status` 分别表示调用结果、逐项受理决定和实际传输结果。

TE 持有本次调用的输入输出容器。调用结束后，后端不得引用这些容器、元素或输出指针。登记与任务的持有期限见[资源描述、位置和有效期](#资源描述位置和有效期)。[后端适配](#附录-a-后端适配)列出具体协议的执行与确认方式。

#### 装配与进度

`TransportFactory::Create(configJson, out)` 要求 `out` 在调用前为空。成功时通过 `std::unique_ptr` 向 TE 交付未启动的独立实例，失败时不交付实例。`Start` 准备设备上下文、队列、线程和通知资源。只有全部选中后端均启动成功，所属 TE 才可用。

同一实例支持并发提交、查询与取消。除 `Transport::Finalize` 外，各接口不得阻塞等待建链、设备完成、队列空位或其他访问排空。执行器轮转活跃批次和未决下标，限制单轮检查量。后端通过事件、原生完成队列或有界的非阻塞查询推进任务。设备回调仅更新本实例状态。应用的 `Wait` 读取 TE 保存的结果，等待超时不会自动取消传输。

#### 内存和文件注册

| 接口 | 输入和输出 | 执行要求 |
| --- | --- | --- |
| `RegisterBuffer(buffer, mode, attrs)` | 登记与注销均要求 `buffer.local` 为真。`mode` 为对端权限上限，`attrs` 为可选输出 | 在 [RegisterMemory](SegmentManager详细设计.md#登记和注销已有内存) 阶段按范围、设备和权限取得或复用本地注册。无需物理登记时仍须验证访问能力。权限变更须先注销 |
| `RegisterFile(file, attrs)` | TE 为已解析成员分配或复用 `MemberID`，提供范围与权限，`attrs` 为可选输出 | 核验成员映射与访问依据，可在执行时获取原生句柄，关闭空闲句柄后仍可凭有效登记重新打开。无法直接访问的私有盘由持盘方登记和执行 |
| `UnregisterBuffer(buffer)`、`UnregisterFile(file)` | 使用原描述，按资源类型独立注销 | 停止新访问，在[注销条件](#取消注销与停机)满足后撤销相应访问能力。注销文件不影响共用的内存登记 |

`attrs == nullptr` 表示本次省略导出。后续可用同一描述与权限补取属性，复用原生登记。成功时覆盖写入可发布的字节串，无附加属性时写入空串。对端通过 `Attributes(name)` 借用属性。凭据的范围和权限不得超过授权上限，无法满足时不得发布直访能力。控制面只交换核验后的属性。

| 注册状态码 | 状态和后续动作 |
| --- | --- |
| `K_OK` | 本实例可使用该记录。重复注册同一记录保持幂等，只需一次对应的注销 |
| `K_NOT_READY` | 后端保留准备状态。TE 用原记录及相同导出要求重试，后端只推进原工作。放弃时调用对应的注销接口 |
| `K_TRY_AGAIN` | 本次未接管准备工作，TE 可在预算内退避重试 |
| 其他失败 | 回滚本次新增状态，已有可用记录不受影响。格式或类型不支持返回 `K_NOT_SUPPORTED`，失效返回 `K_NOT_FOUND`，越权返回 `K_NOT_AUTHORIZED`，参数非法返回 `K_INVALID` |

内存登记时，只有 `K_NOT_SUPPORTED` 表示该后端缺少相应能力。原生注册失败须返回原始错误，由 TE [整批回滚](SegmentManager详细设计.md#登记和注销已有内存)。非成功返回时不得使用导出结果。后台准备不能持有 `attrs` 指针。撤销中的记录不再接受新的注册或提交。独立授权的撤销先停止相关新访问并满足必要的硬件撤权条件，不能直接注销仍被其他访问使用的物理登记。

#### Query 只读判断候选区间

执行器按[固定顺序](TransferExecutor详细设计.md#46-组件接口设计)调用 `Query(batchId, id)`。后端通过 `GetRequest` 只读检查整项请求的方向、两端描述、地址、长度、对齐和当前部署条件。允许在本地准备完成前查询。禁止在查询时建链、注册、导入、预留额度、发起 I/O 或修改登记。

| 结果 | 后端判断 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 能执行完整操作，包括后端内部所需的分片。当前不必有空闲队列或现成连接 | 内存直传选中该后端，停止查询。是否接管以 `Submit` 的逐项结果为准 |
| `K_NOT_READY` | 缺少本地注册后才能取得的静态信息，例如文件系统能力 | 仅补充无需对端建链的本地信息后复查。仍无法判断时排除该路径，不循环探测 |
| `K_NOT_SUPPORTED` | 该后端无法在当前方向、布局或部署约束下完成整项操作 | 排除该候选，尝试同一授权位置的其他可行后端 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 参数越界、权限不足或授权记录已失效 | 终止该项或交由宿主刷新位置，禁止以换后端绕过校验 |

**未登记的本地缓冲。** SHM 和普通 TCP 通过 `Query` 判断能否直接访问原地址。TE 不对原地址调用 `RegisterBuffer`。调用方若改用已登记的收发区，TE 以该实际区间查询候选后端，各后端独立校验登记与访问条件。

**长度和对齐由后端核验。** 后端按实际起点和长度判断内部各片能否执行，包括尾片。若整项超过单条设备命令的上限，但可在后端内部分片完成，仍返回 `K_OK`。若无法覆盖完整区间，返回 `K_NOT_SUPPORTED`。单笔内存直传由同一后端完整执行，TE 不拆分请求重试。

直达路径须覆盖整项请求。涉及存储的直达与多步路径约束见[附录中的存储适配](#ssd-与块设备)。

#### 后端批次的创建与回收

TE 以批次和具体的 Transport 实例为单位配对管理私有状态。`Query` 可以在建批前调用。首次实际选中并准备提交时，TE 调用 `AllocateBatch(batchId, requestCount)`。`requestCount` 是原始输入数组大小，给出可用下标的上界。下标稀疏时，插件可以先准备轻量索引，实际任务按受理量创建。此时不预占发送通道、设备队列或业务内存。

| 条件 | TE 的责任 | 插件的责任 |
| --- | --- | --- |
| 同一组合的首次并发提交 | 合并为一次初始化，完成后才允许 `Submit` 访问该槽 | 准备批次级记录，失败时回滚本次初始化 |
| 建批失败 | 丢弃临时槽，对受影响的项返回错误。本批在该实例上不再提交，不调用 `FreeBatch` | 不留设备访问或异步工作。其他实例已接管的项不受影响 |
| 建批成功 | 可多次提交不同原下标。即使全拒绝、取消或停机，最终也调用一次 `FreeBatch` | 只为已接管项保存可查询结果。当前在途数归零时仍可能收到追加提交 |
| 整批执行结束 | 确定不会再提交、全部已接管结果已交接且相关调用已退出，逐实例调用 `FreeBatch` 并清空私有槽 | 不阻塞等待设备。后台若仍需使用内部对象，须独立持有，不能继续引用槽、登记或用户内存 |

#### Submit 逐项接管

`Submit(batchId, ids, accepted)` 接收一个已准备好的批次和一组互不重复的原下标。后端通过 `GetRequest` 读取请求和描述，复核有效性并保存必要的执行字段。目标为远端内存时，在实际投递前完成原生导入。本地仅[未登记的普通 DDR](SegmentManager详细设计.md#发起方缓冲的登记要求)可由同机 SHM 或普通 TCP 直接访问。若宿主显式准备了已登记发送区，`Request.source` 指向实际发送区。

**并发首次建链。** 选中的 Transport 根据对端实例、设备上下文和通道要求判断哪些操作可以共用连接。对通过校验且有受理额度的操作，`Submit` 填写 `accepted[i] = Status::OK()`，无需等待握手。首项触发异步建链，后续兼容的操作加入同一次建链，TE 通过 `GetTransferStatus` 读取各项终态。受理额度不足时，未接管项返回 `K_TRY_AGAIN`。后端自行决定一次建链需要创建的硬件队列数量。

**限时请求的受理条件。** 对 `timeoutUs > 0` 的操作，后端必须能在到期时停止新投递，并在有限时间内确认旧访问已结束或已可靠隔离，无法再触及原范围。无法满足时，在接管前对该项返回 `K_NOT_SUPPORTED`。同步与异步遵循相同规则，单独取消的能力可选。若异常故障导致无法确认访问结束，须隔离相关资源、保留引用并上报，禁止仅凭等待时长交付终态。

**单项时限。** TE 受理批次时按单调时钟计算各项截止点，检查时间单位换算及加法溢出，不派发已过期项。请求中的 `timeoutUs` 保留原始预算，0 表示不限时。插件在 `Submit` 中调用 `GetDeadline(batchId, id)`，保存本地绝对截止点。排队、建链、换路和分片共用这一时限。传往其他进程时只传剩余时长。原生派发前复核实例、登记代次、授权、范围、方向和剩余时间。已接管但尚未投递便到期时交付 `K_TRANSFER_TIMEOUT`、`UNCHANGED` 和 0 字节的终态。已投递项按[访问结束条件](#gettransferstatus-读取终态)处理。

`ids` 非空，`accepted` 按本次调用的输入顺序覆盖写入。`accepted[j]` 对应 `ids[j]`，例如 `ids = [0, 4]` 的第二个决定写入 `accepted[1]`。先为全部受理决定准备好输出空间，再将任务交给设备或后台线程。

- **调用失败。** 只允许在接管任何项之前返回失败，例如空批次返回 `K_INVALID`。此时 `accepted` 为空，本次调用无访问、无在途工作、无完成事件。之前调用已接管的项继续推进。
- **调用成功。** `accepted.size() == ids.size()`。逐项检查 `accepted[i]`，即使所有项被拒绝，完整交付逐项结果也返回 `Status::OK()`。一旦接管任一项，必须填写所有结果，未接管项写明失败原因。禁止用整体错误覆盖已经接管的操作。

| `accepted[i]` 的状态码 | 后端承诺 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 已接管，必须为该项保存唯一稳定的终态。即使在 `Submit` 返回前已经完成，也遵守这一规则 | 保留登记和在途引用，开始查询该项 |
| `K_TRY_AGAIN` | 暂无额度，未受理、无副作用、不会产生完成事件 | [直接报告 `K_TRY_AGAIN`](TransferExecutor详细设计.md#提交队列已满)，不换后端，不重新排队 |
| `K_NOT_SUPPORTED` | 当前组合或布局无法执行，未受理 | 在同一指定位置尝试其他合规路径 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 未受理，参数越界、权限不足或找不到有效注册 | 停止该次尝试，禁止靠切换后端绕过授权或边界检查 |
| 其他错误 | 未受理，未访问数据且不会产生事件 | 按错误类型处理，实例停机时停止向其提交 |

除 `K_OK` 外，所有受理结果均须保证该项没有数据访问、没有保留异步工作且不会交付完成事件。一旦操作已交给设备或无法排除执行的可能，必须标为已受理。即使同批其他项失败，也不能把已提交的前缀退回给 TE。后端可以合并原生 I/O，但须为每个受理的编号独立报告结果。

#### GetTransferStatus 读取终态

`GetTransferStatus(batchId, id, out)` 非阻塞读取已接管项的快照。每次调用先清空旧输出。返回的 `Status` 表示查询本身是否成功，传输结果放在 `out->status` 中。

| 调用结果 | `out` | TE 行为 |
| --- | --- | --- |
| `K_OK` | 空 | 正常在途，保留引用并稍后再查。无需在每次查询时构造错误状态 |
| `K_OK` | 有值 | 本次访问已经结束，按 `Completion` 决定交付结果或安全换路 |
| 非 `K_OK` | 空 | 查询未取得有效快照。保留引用，诊断、恢复或隔离受影响的范围。不能据此报告传输失败或释放资源 |

插件先写入完整结果，再发布就绪状态。多个线程可以重复读取同一终态，读者不得删除成员记录。TE 在当前实例和原下标仍匹配时只结算一次，结算后不再为该项发起新查询。用户通过 `Wait` 访问 TE 的结果。单项传输失败也必须在访问已停止或已可靠隔离后才能成为终态。

```cpp
std::optional<Completion> out;
Status rc = transport.GetTransferStatus(batchId, id, out);
if (!rc.IsOk()) {
    HandleQueryError(rc);
} else if (out) {
    ProcessTerminalResult(*out);
}
```

| `Completion` | 含义 |
| --- | --- |
| `K_OK`、`PREFIX`、`bytes == length` | 整个操作已完成，目的端满足约定的可见性，后端不再访问两端 |
| `K_CONNECT_FAILED`、`UNCHANGED`、`bytes == 0` | 仅本路径建链失败。本次尝试从未下发数据，且后端已解除本次尝试的全部访问。TE 据此核验[自动回退条件](TransferExecutor详细设计.md#建链失败后的自动回退) |
| 其他错误、`UNCHANGED`、`bytes == 0` | 目的范围未改变。仅凭这两个字段无法证明失败发生在投递前，也不能据此切换协议 |
| 非成功、`PREFIX` | 只写入了已知连续前缀，其余未改动。短读或短写按 `K_IO_ERROR` 返回，只有可安全重放时才可续传 |
| 非成功、`UNKNOWN` | 目的端影响范围不确定。`bytes` 仅计可确认的字节，不能据此认定前缀可用或重放写入 |

`K_CONNECT_FAILED` 是本设计为 `Completion.status` 定义的通用建链错误码。Transport 保留厂商错误原因，TE 按错误码判定。权限错误、登记失效、请求超时、通用设备错误和投递后的断链保留各自语义。`GetTransferStatus` 调用本身失败也不能作为某项建链失败的依据。

`bytes` 不得超过本次操作的 `length`，未确认任何字节时填 0。无法确认停止访问时保留在途状态并记录异常。访问结束后若写入影响仍未知，保留原始错误，按 `UNKNOWN` 交付，禁止自动重放。将多项合并成一个原生请求时，后端须保留编号映射。原生失败无法分辨各项影响时，分别按 `UNKNOWN` 报告。若需要精确的独立结果，选择更小的原生批次。可定位到某条连接的故障只隔离受影响的访问，无法推进整个实例时才报告实例级错误。

#### 取消、注销与停机

| 接口 | 输入及行为 | 返回值和责任 |
| --- | --- | --- |
| `Cancel(batchId, id)` | 请求取消本实例接管的一项，不能破坏其他请求 | `K_OK` 仅表示接受意图，最终结果仍由 `GetTransferStatus` 提供。不支持独立取消返回 `K_NOT_SUPPORTED`。确认取消返回 `K_RPC_CANCELLED`，若正常完成抢先发生则保留真实结果 |
| `UnregisterBuffer(buffer)` | 停止该本地范围的新访问，撤销准备或解除本地内存注册。确认不再使用这份记录后才能清除关联 | 成功后不再访问该记录。共享的物理注册在最后一份引用离开后释放 |
| `UnregisterFile(file)` | 停止该成员的新访问，收尾准备工作及在途 I/O，按设备要求归还线程资源并释放该成员的后端引用 | 即使原生句柄已释放，也须完成该记录的注销。成功后不再使用该记录，不得删除文件、归还业务区间或注销无关缓冲 |
| `Drain()` | TE 停止派发后，通知所有后端停止接收新登记和新提交 | 非阻塞返回，`K_OK` 表示开始排空。继续推进每个已接管项，直至 TE 取得全部结果 |
| `Transport::Finalize()` | 所有已受理操作的终态已收齐，相关后端批次已释放，剩余登记已注销，其他接口调用已结束。TE 在后台调用一次，阻塞等待线程和回调退出，释放后端私有资源 | `K_OK` 表示后端已退出，TE 可以销毁该实例。失败时返回实际错误，TE 保留未确认安全的资源并上报 |

TE 在注销前停止新引用并满足撤权条件。两类注销都使用注册时的原记录。仍在准备、访问、清理或相关终态尚未交接时返回 `K_NOT_READY`，TE 保留记录并推进后重试。支持该类型但找不到登记时返回 `K_NOT_FOUND`。无法证明撤销安全时报告错误并隔离相关资源。

`Drain` 生效后，新登记、建批和提交返回 `K_SHUTTING_DOWN`。排空期间仍支持 `GetTransferStatus`、`Cancel`、`FreeBatch` 和已实现的注销操作。后端不能等到 `Finalize` 才启动排空。TE 收齐终态、释放批次、完成撤权与注销，再调用 `Finalize`。解除物理登记与业务空间归还分别执行。

## 6. 约束与风险

### 6.1 约束

| 序号 | 约束 | 违规后果 |
| --- | --- | --- |
| 1 | 每个后端保证同一实例及同批不同项的并发安全，TE 不通过全局互斥锁串行化请求 | 同批多次投递、状态查询或取消竞争可能导致重复结算或阻塞无关请求 |
| 2 | 后端仅访问获准的字节范围。缓存按对端实例、代次和实际设备校验 | 同址复用、重启或撤权后仍可能访问旧资源 |
| 3 | 逐项受理前准备结果空间。已受理项只有在访问停止或可靠隔离后才可交付终态 | 引用提前释放，迟到写入可能破坏复用后的数据 |
| 4 | 先停止新工作，收齐终态、释放批次并注销登记，最后阻塞退出 | 回调可能访问已析构的实例，或因提前停止进度线程而无法排空 |

### 6.2 性能与资源上限

`Transport` 位于每项传输的性能关键路径。登记与批次初始化的开销可以分摊，逐项能力判断、投递和终态查询直接影响端到端时延。

| 环节 | 主要影响 | 验证方法 |
| --- | --- | --- |
| `Query` | 重复查找登记、打开连接或加载运行库放大候选数量的成本 | 分离登记、首次建链和稳态。命中引用时不重新探测、建链或导入 |
| `Submit` | 合批减少投递次数，过大分组可能放大排队时延 | 逐项记录受理，分别观察原生投递数、拒绝率和批次尾时延 |
| 进度与回收 | 慢项占用结果槽，错误地延迟归还硬件额度会阻塞其他批次 | 验证原生资源可安全归还时及时复用，已完成记录可读到 `FreeBatch`，用户长期保留句柄不占用设备额度 |

设备队列、任务额度和批次记录的上限由各后端设置。执行器不预留设备额度。容量验证分别统计可受理项数、尚未交付的终态数和私有记录占用，检查达到上限时新项被拒绝、在途项仍可完成。

### 6.3 风险与诊断

| 序号 | 风险和触发条件 | 影响范围 | 诊断依据 | 缓解与恢复 |
| --- | --- | --- | --- | --- |
| 1 | 启动或本地登记失败 | 所属 TE 或本批新增登记 | 插件名、失败阶段、原始错误、准备尝试次数 | 启动失败逆序回滚。登记返回 `K_NOT_READY` 时复用原记录继续推进，放弃时执行注销 |
| 2 | 建链或投递失败 | 对端连接及关联请求 | 实例、原下标、投递状态和目的端影响 | 区分未受理和已受理。仅执行器可按[回退条件](TransferExecutor详细设计.md#建链失败后的自动回退)改选路径。队列满直接报告 |
| 3 | 状态查询失败、设备超时或完成丢失 | 尚未确认结束的在途范围 | 原生错误、最久未决项和排空进度 | 保留登记及任务引用，隔离受影响的资源。确认不再访问后，按实际影响交付终态 |
| 4 | 排空、撤权、注销或退出失败 | 相关实例及登记 | 区分 `Drain`、注销、`Finalize` 的返回状态，核对剩余回调 | 保持未确认安全的资源有效并上报。其他独立实例继续推进，禁止重复清理 |

#### 后端自定义指标

应用通过 [`TransferEngine::GetMetrics()`](详细设计.md#读取和汇总指标) 获取累计快照。TE 统计逻辑请求与投递次数，各后端按实例记录原生指标。`transport.h` 未定义对外的指标注册方法，指标存储与采集句柄由内部实现管理。

1. 启动时按名称与类型登记所需的原生指标，保存类型化句柄。实例启动失败时同步清理。插件库和工厂可复用，指标值按实例隔离。
2. 在原生操作的观测点直接使用句柄更新，避免字符串查表、访问宿主全局指标槽或等待设备。指标存储负责并发更新和快照读取的同步。
3. TE 读取时按插件名分组，在读取期间保持实例和指标存储有效。返回的快照独立于插件生命周期，读取过程不触发设备查询或插件加载。

指标采集点与原生操作对应。HIXL 每次实际发起读取时递增 `hixl_rh2d_read_request_total`，UB 在观测在途工作请求数时更新 `urma_inflight_wr_count`。指标句柄属于实现细节，不增加 `Transport` 虚函数。

例如，同一批次包含一次 64 KiB 的 UB 写和两次 32 KiB 的 HIXL 读。若 UB 拆成两条 WR，HIXL 把两次读合为一次原生调用，全部成功后，TE 统计一批、三项成功和 128 KiB 有效载荷。UB 观察两条 WR，HIXL 统计一次原生读取。分片、合批和安全回退不会改变原始请求数。

## 7. 落地步骤

### 7.1 TE 核心与插件装配

| 阶段 | 组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | TE 与 Plugin | 实现工厂加载、实例创建、`Start`、`Drain` 与后台 `Finalize` | `transport.h`、插件加载器 | 可控插件完成 IT1 的启动、失败回滚与独立退出 |
| P0 | SegmentManager | 提供可复用的稳定描述、权限收窄、属性导出和整批回滚 | 资源描述与段发布能力 | IT2 通过，失败后无部分发布，无多余原生引用 |
| P0 | TransferExecutor | 实现四个访问器、实例槽、逐项受理、终态归并与批次清理 | 已解析请求与原下标关联 | IT3 通过，拒绝项无访问，成功建批与释放次数相等 |

### 7.2 协议后端与业务接入

| 阶段 | 组件 | 交付内容 | 前置依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| P0 | SHM、TCP | 分别接入共享映射与消息传输，复用同一套后端契约测试 | 主机环境及对应插件 | 单独启用和同时启用时，完成条件均符合[内存后端](#内存后端)约定 |
| 设备联调 | UB、HIXL | 独立插件、设备注册、异步执行与故障隔离 | 对应设备与运行库 | 各后端通过 IT1 至 IT3 和协议专属测试，未选中时无需其设备依赖 |
| 集成验证 | SDK、Worker | 分别装配 TE，复用原请求接入读写流程 | 对应协议已完成联调 | 验证数据、权限、业务资源持有及端到端时延。更换后端无需修改请求 |
| 存储专项 | 文件与块设备后端 | P0 通过模拟实现检验预留接口，真实设备另行验证 | 已授权的成员描述及访问依据 | 模拟验证与真实设备验收结果分别记录 |

## 8. 测试方案

### 8.1 单元测试（UT）

以下为 `yuanrong-datasystem/tests/ut/transfer_engine/` 下的测试文件规划。公共契约测试使用可控后端记录接口顺序、原下标、引用数和原生访问次数，通过同步点控制并发交错。覆盖率按表中列出的分支和状态转换统计。

| 文件 | 覆盖点 | 输入与触发条件 | 断言 | 覆盖率目标 |
| --- | --- | --- | --- | --- |
| `transport_lifecycle_test.cpp` | 创建、启动、排空、退出 | 取得部分资源后启动失败，排空期间提交新项，延迟回调退出 | 只回滚本实例。排空后拒绝新工作，已受理项仍可查询，回调退出后才能销毁 | 覆盖启动与退出的成功、失败路径 |
| `transport_registration_test.cpp` | 登记、属性、权限与注销 | 原记录重入、补取属性、慢注册、两段共享物理登记、撤销后换代 | 原生注册不重复，旧凭据不再有效，最后一份引用解除后才释放 | 覆盖注册状态表各分支及独立注销 |
| `transport_query_test.cpp` | 只读能力判定和范围检查 | 未登记 DDR、非零起点、尾片不对齐、64 MiB 写入与 16 MiB 单命令上限 | 无建链或登记副作用。可分片时只提交一项，尾片无法覆盖时排除候选 | 覆盖 `Query` 结果表和边界区间 |
| `transport_batch_test.cpp` | 并发建批、追加与配对释放 | 两个线程首次选中同一实例，注入建批失败、全拒绝及回退后追加 | 只建批一次，失败无提交和释放，成功恰好释放一次，追加不重置截止点 | 覆盖建批表全部条件 |
| `transport_submit_test.cpp` | 受理决定和原下标映射 | 空输入、全拒绝、部分受理、复用输出容器、受理后原生投递失败 | 调用失败输出为空。受理项各有稳定终态，拒绝项无访问和完成事件 | 覆盖调用级和逐项结果分支 |
| `transport_completion_test.cpp` | 完成、查询、取消与回收竞争 | 查询报错、空输出、乱序完成、超时、迟到回调、并发查询与取消 | 无提前注销。查询不消费结果，额度只归还一次，相关调用退出前不释放批次 | 覆盖三种查询结果和三种 `Effect` |
| `transport_file_test.cpp` | 文件接口默认行为与模拟成员隔离 | 纯内存后端调用文件接口，模拟两个成员共用一块 HBM，分别注入注销或注册失败 | 默认返回 `K_NOT_SUPPORTED`。一个成员的失败不影响其他成员或内存登记 | 覆盖默认行为和独立登记、注销 |

后端专属单元测试分别见 [UB](UB详细设计.md#8-测试方案)、[HIXL](HIXL详细设计.md#8-测试方案)、[SHM](SHM详细设计.md#8-测试方案) 和 [TCP](TCP详细设计.md#8-测试方案)。

### 8.2 集成与系统测试（IT / ST）

在 `tests/st/transfer_engine/` 组织跨实例和跨进程验证。先通过可控后端验证调用契约，再按相同用例切换到目标后端。

| 测试 | 对应用例与目标 | 环境与操作 | 故障注入或并发顺序 | 断言 |
| --- | --- | --- | --- | --- |
| IT1 | UC1，目标 2、4 | A、B 两个 TE 使用同一插件，分别启动、访问并退出 | B 首次启动失败。重建 B 后，在 B 仍有在途项时关闭 A，延迟 A 的退出回调 | 启动错误可定位，B 的传输可完成。A 的 `Drain` 后仍能交付结果，`Finalize` 返回前实例未销毁 |
| IT2 | UC2，目标 1、2 | Worker 以 `WRONLY` 登记接收区，SDK 打开段，先读再两次写入相同块的不同区间 | 首次登记延迟，随后刷新登记代次并重试旧引用 | 读被拒绝。打开段无建链或导入。UB 首次写入按块导入，第二次复用，旧代次不能发起新访问 |
| IT3 | UC3，目标 1、2、3 | 采用 [5.1 的 5 项批次](#51-调用接口)，再对模拟存储成员执行非零偏移的读写 | 2 被拒绝，4 先于 0 完成。并发读取终态时暂缓一条查询返回 | 2 无原生访问、无重试。0 和 4 各结算一次，退出并发调用后只释放一次。模拟读写不影响相邻区间 |

#### 后端契约

| 补充验证 | 操作与断言 |
| --- | --- |
| 受理与回退 | 同批返回 `K_OK`、`K_TRY_AGAIN` 和 `K_NOT_SUPPORTED`。仅对返回 `K_NOT_SUPPORTED` 的项继续检查候选。模拟建链失败后的追加提交，原下标、登记版本和截止点不变，旧后端迟到快照不覆盖新结果 |
| 回收与取消 | 分别保留用户句柄、提前销毁句柄或不调用 `Wait`，核对后端回收时点不变。测试取消不受支持、取消后原操作成功、短读和目的端影响未知。无终态时始终保留访问引用 |
| 故障与隔离 | 在同一 TE 中为两个后端保留在途操作，注入设备移除、查询失败、排空失败、注销未完成或驱动阻塞。两者均收到 `Drain`，安全的后端可独立退出。未确认安全的资源保持有效，故障有记录且无重复清理 |
| 模拟文件与设备 | 覆盖同段不同文件的相同偏移、不同提供方的相同成员号和非零授权起点。验证完整直达与宿主已提供中转区的组合路径，同一缓冲无法供相邻两步使用时不得组合 |
| 存储专项 | 按 [NVMe-oF 示例](#nvme-of-直读示例)验证无存储端 TE 的回读，分别检查可 DMA 的 DDR、HBM 直达、显式中转和无法直达且无中转区的错误。对同一组对齐与非对齐请求比较启用直读前后的结果，并注入直读后端启动失败 |

### 8.3 性能与恢复验证

1. **基线与统计口径。** 在相同设备、网络拓扑、对象大小、批量与并发度下，使用相同的 `kvtest` 用例对比现有路径和 TE 路径。分别记录冷启动、首次访问和稳态端到端平均时延、P99、P99.99 和 PMax。UB 的负载与验收阈值沿用既有 `kvtest` 验收口径。
2. **关键路径。** 记录原生登记、导入、投递、拒绝和完成次数。稳态命中不得重复登记或建链，查询不得再次访问载荷。对比任务额度、设备队列和批次记录的占用及回收时机。
3. **恢复。** 在连接重建、登记换代和实例重启后重放同一组请求，核对数据内容、原下标和引用计数。旧凭据、旧连接及迟到回调不得影响新请求。设备可见性和原生资源释放须在相应硬件环境中验证。

## 附录 A 后端适配

各实现遵循 [4.1 的必选接口](#41-类图)。纯内存后端可沿用文件接口的默认行为。存储后端还需实现文件登记与注销，负责内存与存储之间的传输。两者共用[Transport 契约](#54-transport-接口契约)的逐项接管和完成规则。

[内存后端](#内存后端) · [SHM](SHM详细设计.md#shm-建链与一次拷贝) · [GDS、SPDK 与文件 I/O](#ssd-与块设备) · [地址换算](#ub-与-hixl-共用的地址换算) · [UB 与 URMA](UB详细设计.md) · [HIXL](HIXL详细设计.md)

### 内存后端

| 环节 | 接入要求 |
| --- | --- |
| 能力 | 按源和目的的介质、设备、地址域、可达性及方向判断。单向能力不能推导出反向能力 |
| 本地注册 | 按描述注册或复用设备资源。后端私有的设备注册范围不能放宽授权边界 |
| 远端导入 | 从 `GetRequest` 取得目标授权描述，接管后按需建链并导入。后端管理导入句柄的复用与释放，派发前核验两端登记和授权 |
| 执行 | 使用 `req.source` 和目标发布地址，按[地址与偏移规则](#资源描述位置和有效期)换算设备地址。队列对、网卡、设备流和厂商事件由各后端管理 |
| 完成 | 本地发送完成不足以证明远端可见时，补充远端确认或设备同步后再交付成功 |

设备内存写入成功后，消费者按约定同步并随后提交的工作应能读取新数据。后端负责在交付终态前完成所需的设备同步或远端确认。并发运行且未参与同步的算子不在保证范围内。文件写入成功保证约定读路径可见，持久化由独立能力保证。

不同后端可以使用不同的原生进度机制。`GetTransferStatus` 始终按一项已接管请求返回可重复读取的结果。

| 后端 | 插件内的执行和进度 | 单项成功结果的记录条件 |
| --- | --- | --- |
| RDMA | 接管后按需建链，内部拆分工作请求并收取 CQ 事件 | 所有片段访问已结束，目标范围完整可见 |
| 普通 TCP | 插件独占 libzmq Socket，事件循环推进建链、分片消息和协议确认 | 目的端全量可见、两端访问均结束。消息入队、发送缓冲释放和对端确认分别判断 |
| SHM | 建立或复用共享映射，在两端之间执行一次载荷拷贝 | 完成拷贝并确认可见，查询不再访问载荷 |
| UB | 汇总 JFC 事件，关联分片和 Gather Write 中的各项 | 当前项已被完整覆盖并完成必要的设备同步 |
| HIXL | 在引擎所属上下文推进异步组，保留成员与原生句柄的关系 | 根据原生组结果确认各成员的实际访问与可见性 |

后端实现分别见 [SHM 建链与一次拷贝](SHM详细设计.md)、[TCP 收发与确认](TCP详细设计.md)、[UB 批量投递](UB详细设计.md)和 [HIXL 异步组](HIXL详细设计.md)。

### SSD 与块设备

存储场景保留既有接口与换算示例，具体后端的落地和验收另行安排。

<details>
<summary>展开文件、块设备与直读路径的适配约束</summary>

**直达能力。** 声明直达的路径须对整个请求范围保证直达。例如同一文件的不同长度可能触发不同的 [cuFile 兼容路径](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/usage.html)。无法保证时返回 `K_NOT_SUPPORTED`。显式多步传输仅在宿主已提供合适的中转区时可选，后端不得为业务隐式分配中转池。

多步路径须使用同一块实际中转缓冲验证相邻两步。先确认读盘后端能写入该缓冲、网络后端能读出该缓冲，再开始该窗口的读盘。只验证两端都支持 DRAM 无法证明缓冲可共用。

`GetRequest` 返回的目标描述引用 `FileDesc` 时，`READ` 将选定成员的数据读到本地内存，`WRITE` 从本地内存写入该成员。后端使用已确认的段发布实例、成员、资源代次及本地文件或设备上下文。`Transport::RegisterFile` 只准备读写所需的本地资源。后端按 `FileDesc` 执行 I/O，无需接入 `StorageAllocator`。注销时仅释放登记引用和后端资源。业务版本发布和可选持久化独立处理。

#### 文件与设备句柄的复用

TE 管理 `FileDesc` 的登记与注销。**每个 Transport 自行决定原生句柄何时获取、共享、缓存和释放。** 例如，同机直写时即使 Worker TE 从未打开该文件，SDK 进程中的后端也必须独立满足以下约束。

| 资源条件 | 后端可以采用的策略 | 回收条件 |
| --- | --- | --- |
| 登记期间可能被删除的文件，包括单对象文件和动态容器文件 | 按需打开，重叠执行的操作可共享句柄 | 后端在报告最后一项在途操作的终态前，释放会阻碍文件回收的引用，包括文件描述符和设备对文件的注册 |
| 明确保证登记期间一直有效的文件，例如固定容器文件 | 跨请求复用句柄，也可在空闲时提前关闭 | 注销时释放该记录的引用。归还文件中的某个区间不会注销整个文件 |
| NVMe 或 NVMe-oF 命名空间 | 复用已验证的设备上下文、控制器和队列 | 归还某个区间不要求断开连接。注销时释放本记录的引用，其他成员可继续使用共享资源 |

**判断依据。** 若存储提供方明确保证某个文件在登记期间持续有效，TE 可通过 `FileDesc::Attributes` 将这一条件传给执行端后端。后端自行选择缓存策略。没有这项保证时按动态文件处理。仅凭文件名、容器布局或 `FileDesc` 仍然有效，无法推断文件可以长期保持打开。重新打开或复用时仍须核验成员映射、登记代次与访问权限。块设备还须核对命名空间身份。

**并发与异常。** 后端须协调句柄复用与最后一次释放。动态文件在仅完成登记、提交被拒绝或准备被放弃时也不得留下阻碍回收的空闲引用。尚有并发操作时，只结束本次操作的使用。最后一项被取消、超时或失败时，同样要完成必要的清理再通过 `GetTransferStatus` 交付终态。关闭原生句柄不改变其他文件的登记，也不触发业务空间归还。

**成员记录退出。** TE 可以在成员闲置时通过 `UnregisterFile` 回收登记记录，避免动态文件的元数据持续增长。后端即使已关闭原生句柄，也要完成该记录的注销。实例注销时排空其余记录。后续访问仍有效的文件时，TE 可按需重新解析和登记。

#### 位置换算

同一文件成员中的多笔分配共用 `FileDesc`。假设 `baseOffset = 4 MiB`，对象从文件内 12 MiB 处开始。读取对象内偏移 64 KiB 处的 8 KiB 时，`Request.targetOffset = 12 MiB + 64 KiB`。后端按 `Request.targetOffset - FileDesc.baseOffset` 计算窗口内偏移，得到 `8 MiB + 64 KiB`。使用文件绝对坐标的接口直接传入 `12 MiB + 64 KiB`。若目标是具有相同字节坐标的 NVMe 命名空间，逻辑块大小为 4 KiB，则起始 LBA 为 3088，块数为 2。

对已登记的 GPU 缓冲，若 GDS 后端在自己的设备记录中查到实际注册基址 G，`BufferDesc.address = G + 128 KiB`，请求起点相对登记地址再偏移 4 KiB，则传给 cuFile 的基址仍为 G，缓冲偏移为 132 KiB。文件偏移单独计算。

#### NVMe-oF 直读示例

**由节点 A 管理远端命名空间。** A 上的应用调用 `StorageAllocator::Create` 创建 `NVME` 实例 `storage`，管理经 NVMe-oF 可达的命名空间窗口。应用将 `storage.Describe()` 登记到 A 的 TE，使用 `LOCAL_SEGMENT` 访问。远端只需提供存储服务。若窗口由 Worker 的分配器管理，则由 Worker 登记，SDK 通过 `OpenSegment` 取得 `workerSeg`，直连设备时也沿用该句柄。

**从已写入的区间回读。** 应用用 `StorageAllocator::Allocation allocation` 接收 `storage.Allocate(bytes, allocation)` 的结果，写入后保留这笔分配。示例从分配内偏移 64 KiB 处读取 8 KiB。调用前已核验分配有效、至少写入 72 KiB、偏移加法不溢出，且 `dst` 指向至少 8 KiB 的已登记 DDR 或 HBM 缓冲。`ReadRemote` 是应用侧示例函数，传给 TE 的只有请求。

```cpp
/**
 * @brief Register the storage scope and local destination for subsequent reads.
 * @param[in,out] te Initialized engine.
 * @param[in] storage Storage scope to register.
 * @param[in] dst Base address of the destination to register.
 * @param[in] size Destination length in bytes.
 * @return The first error or K_OK. A memory error leaves the storage registration active.
 */
Status Setup(TransferEngine &te, const StorageAllocator &storage, void *dst, size_t size)
{
    auto status = te.RegisterStorage(storage.Describe());
    if (!status.IsOk()) {
        return status;
    }
    return te.RegisterMemory({{dst, size}});
}

/**
 * @brief Read 8 KiB starting 64 KiB into an existing allocation.
 * @param[in] te Engine with the storage scope and destination registered.
 * @param[out] dst Destination with at least 8 KiB of writable space.
 * @param[in] allocation Live allocation covering the requested subrange.
 * @return The synchronous call status and the result of this read.
 */
TransferResult ReadRemote(TransferEngine &te, void *dst, const StorageAllocator::Allocation &allocation)
{
    const uint64_t offset = allocation.offset + 64 * 1024;
    Request req{Request::OpCode::READ, dst, LOCAL_SEGMENT, offset, 8 * 1024};
    req.location = allocation.location;
    return te.TransferSync({req});
}
```

调用方检查 `Setup` 的返回值。若内存登记失败，调用方负责注销本次新建的存储登记。读取后检查调用状态与单项终态。该项成功即表示指定范围已完整交付。A 的 TE 根据 `Location` 解析对应的命名空间，结合接收内存的登记结果选择路径。若部署要求绕过主机内存，只有能证明满足该约束的后端才可参与执行。没有合适路径时该项返回 `K_NOT_SUPPORTED`。详见[位置解析与后端选择](SegmentManager详细设计.md#段与文件成员)。

下图使用同一段示例代码。A 的接收缓冲为可供 SPDK 直接访问的 DDR。假设 `allocation.offset` 为命名空间内的 12 MiB，逻辑块大小为 4 KiB。应用加上分配内偏移 64 KiB 后将结果填入请求，起始逻辑块号为 3088，读取长度为两个块。

```mermaid
sequenceDiagram
    participant App as A 端应用
    participant Alloc as A 端 StorageAllocator
    participant TE as A 端 TE
    participant S as A 端 SPDK 后端
    participant N as 远端 NVMe-oF target
    App->>Alloc: Describe 查询 NVME 实例
    Alloc-->>App: StorageDesc
    App->>TE: RegisterStorage 登记存储实例
    App->>TE: RegisterMemory 传入 DDR 范围列表
    Note over App,Alloc: 应用保留原始 Allocation
    App->>TE: TransferSync 提交本地段、Location、实际偏移和长度
    TE->>TE: 核验实例、范围和权限
    TE->>S: Query 检查对齐和 DMA 条件
    S-->>TE: K_OK，整个区间满足 DMA 条件
    TE->>TE: 选中 SPDK
    TE->>S: RegisterFile 准备块设备访问
    TE->>S: AllocateBatch 准备本批记录
    TE->>S: Submit 提交读取
    S-->>TE: 已受理
    S->>N: 按需建立或复用存储连接
    N-->>S: 确认目标命名空间
    S->>N: 从 LBA 3088 读取 2 块
    N-->>S: 数据到达 A 的 DDR，命令完成
    TE->>S: GetTransferStatus 查询本项
    S-->>TE: 8 KiB 已可见
    TE->>S: FreeBatch 释放批次记录
    TE-->>App: 返回本项成功
```

#### 原生接口适配

| 后端 | 文件注册和提交 | 完成与异常 |
| --- | --- | --- |
| [io_uring](https://man7.org/linux/man-pages/man3/io_uring_prep_read.3.html) | 引用本机 fd 或已登记文件索引，按字节偏移填 SQE，用 `user_data` 关联原操作 | 读取原操作 CQE 的 `res`。[取消请求](https://man7.org/linux/man-pages/man3/io_uring_prep_cancel.3.html)有独立结果，不能当作原操作完成。需处理短 I/O |
| [SPDK NVMe 驱动](https://spdk.io/doc/nvme.html) | 依据已选存储路径连接或复用控制器，核验命名空间身份和块大小。准备可用于该队列的 [DMA 缓冲](https://spdk.io/doc/memory.html)，以命名空间、队列对、缓冲地址、起始 LBA 和块数调用 [`spdk_nvme_ns_cmd_read` 或 `spdk_nvme_ns_cmd_write`](https://spdk.io/doc/nvme_8h.html) | 驱动队列进度并处理回调，检查实际完成状态。NVMe-oF 可达性不能单独证明 HBM 可作为 DMA 目标 |
| [SPDK bdev](https://spdk.io/doc/bdev_pg.html) | 打开或引用设备描述符，执行时使用所属线程的 I/O channel。按选用的字节或块接口检查对齐，按需换算 LBA | [原生提交](https://spdk.io/doc/group__bdev__io__submit__functions.html)成功后由回调写入后端完成队列。若已向 TE 受理，后续即使原生提交失败也要交付终态。释放原生 I/O 对象后仍须保留可供 `GetTransferStatus` 读取的结果 |
| [GDS / cuFile](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/cufile-api-functional-specification.html) | 本机注册文件句柄，按需登记设备缓冲，分别传入文件偏移和缓冲区偏移 | 关联每项完成记录，检查实际完成字节和设备同步条件。不能用批次取消请求代替单项终态，也按[直达条件](https://docs.nvidia.com/gpudirect-storage/o-direct-guide/index.html)排除经主机缓冲的兼容路径 |

共享文件和远端块设备可由能直接打开它们的节点执行。远端私有盘在持盘方注册，发起方不得将对端的 fd 当作本地句柄。若存储后端只能读到 DRAM，TE 在后续阶段衔接网络或设备传输。文件空间管理、业务版本发布和可选持久化均在传输契约之外。

</details>

### UB 与 HIXL 共用的地址换算

以下示例参考 `yuanrong-datasystem` 的 UB 实现（`061b6c1b5`）和 HIXL 实现（`4cef6cf78`），路径均相对该仓库根目录。示例描述接入目标及需要改造的边界。

A 和 B 分别构造 TE，调用 `Initialize()` 装配传输后端并确认成功。B 在自己的 TE 上登记目标内存、打开 A 发布的段，从 A 的 DRAM 读取 64 KiB。UB 示例读入 B 的 DRAM，HIXL 示例读入 B 的 Ascend HBM。两者使用相同的公开 `READ` 和内部参数。实际选路还须验证内存来源、设备和传输方向。

| 位置 | B 持有的 `BufferDesc` | 描述起点 | 可见长度 | 相对偏移 | 实际地址 |
| --- | --- | --- | --- | --- | --- |
| A 的远端内存 | `remote` | `0x10020000` | 256 KiB | 32 KiB | `0x10028000` |
| B 的本地内存 | `source` | `0x20000000` | 128 KiB | 4 KiB | `0x20001000` |

A 在 `0x10000000` 开始的大块中发布获准区间，`RegisterBuffer(published, Permission::RDWR, &attrs)` 返回后端属性。B 打开段并保存 A 的授权描述。B 本地接收区从 `0x20001000` 开始，请求的 `targetOffset` 为远端发布地址 `0x10028000`。两者相对上表描述起点分别偏移 4 KiB 和 32 KiB。

```cpp
// In Query or Submit, borrow exactly the record selected by the engine.
auto [req, source, target] = GetRequest(batchId, id);
if (!source) {
    return Status(K_NOT_SUPPORTED, "Registered local memory required");
}
bool read = false;
uint64_t localAddr = 0;
uint64_t remoteAddr = 0;
Status rc = MapPeerMemory(req, *source, target, read, localAddr, remoteAddr);
```

调用方先检查 `rc`。查询只检查范围、方向和能力，提交时还要将设备执行需要的字段保存到插件任务。后端按 `GetDeadline` 返回的截止点准备连接并控制投递。

TE 持有描述和实际访问引用，后端在派发前确认连接覆盖当前登记。B 关闭段时释放对 A 的描述引用，UB 或 HIXL 自行清理相关导入句柄或会话。B 注销本地接收区时才调用 `UnregisterBuffer(source)`。A 的本地登记由 A 撤销。UB 与 HIXL 复用文件注册、注销的默认实现，在 `Query` 发现文件目标时返回 `K_NOT_SUPPORTED`。

以下 C++17 辅助函数使用请求和授权描述计算本地、远端实际地址。调用方已核验业务授权、设备和登记版本。

<details>
<summary>MapPeerMemory 的 C++17 实现</summary>

```cpp
namespace datasystem::v2 {

/**
 * @brief Resolve the initiator and peer addresses for the requested transfer direction.
 * @param[in] req Validated request with absolute addresses.
 * @param[in] source Registered local range.
 * @param[in] target Borrowed target descriptor.
 * @param[out] read True for READ, false for WRITE.
 * @param[out] localAddr Address in the initiating process.
 * @param[out] remoteAddr Published address in the remote process.
 * @return OK when the full ranges and direction are valid.
 */
Status MapPeerMemory(const Request &req, const BufferDesc &source,
                     const DescRef &target, bool &read,
                     uint64_t &localAddr, uint64_t &remoteAddr)
{
    using Memory = std::reference_wrapper<const BufferDesc>;
    if (!std::holds_alternative<Memory>(target)) {
        return Status(K_NOT_SUPPORTED, "Peer transfer requires a memory target");
    }
    const auto &remote = std::get<Memory>(target).get();
    if (req.length == 0 || !source.local) {
        return Status(K_INVALID, "Expected a local buffer and a nonzero length");
    }
    if (remote.local) {
        return Status(K_NOT_SUPPORTED, "Expected a remote buffer");
    }
    if (req.opcode != Request::OpCode::READ && req.opcode != Request::OpCode::WRITE) {
        return Status(K_INVALID, "Invalid transfer opcode");
    }
    read = req.opcode == Request::OpCode::READ;
    if (read ? (!remote.readable || !source.writable)
             : (!source.readable || !remote.writable)) {
        return Status(K_NOT_AUTHORIZED, "Buffer permissions reject this direction");
    }
    const auto local = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(req.source));
    auto fits = [&](const BufferDesc &buffer, uint64_t address) {
        if (address < buffer.address || req.length - 1 > UINT64_MAX - address) {
            return false;
        }
        const uint64_t offset = address - buffer.address;
        return offset <= buffer.length && req.length <= buffer.length - offset;
    };
    if (!fits(source, local) || !fits(remote, req.targetOffset)) {
        return Status(K_INVALID, "Access outside registered range");
    }
    localAddr = local;
    remoteAddr = req.targetOffset;
    return Status::OK();
}
} // namespace datasystem::v2
```

</details>

只有返回 `K_OK` 时三个输出才有效。派发前还须检查原生地址和长度字段宽度。若 B 从相同本地位置写回 A，须确认本地可读且打开段时已取得远端写权限，再将 `opcode` 改为 `WRITE`，两份描述及各自偏移保持不变。对于由 A 主动推送到 B 的读盘回填，即使用户在 B 发起 `READ`，A 上的网络步骤也是 `WRITE`。
