# Transport 详细设计

| 属性 | 内容 |
| --- | --- |
| 创建 / 修改 | 2026-12-30 / 2026-12-30 |
| 阶段 | 内存传输契约与后端联调，存储保留接口 |
| 前置 | [TransferEngine 总篇](详细设计.md) · [执行器](TransferExecutor详细设计.md) |

## 1. 需求背景与目标

不同后端可以同步拷贝、向设备提交命令，或在事件循环中收发数据。执行器需要在调用线程内知道哪些下标已被接管，在稍后的进度处理中知道哪些范围已不再被访问。`Transport` 将这两个时刻分开，统一交接协议，保留每个后端的分片、并发和资源复用方式。

| 序号 | 继承的设计目标 | 验收条件 | 阶段 |
| --- | --- | --- | --- |
| 1 | 上层无需选择协议 | 同一请求可交给不同合法后端，业务只观察受理和完成结果 | P0 |
| 2 | 复用同一实现 | 多入口共享契约，独立实例不能串用任务或凭据 | P0 起 |
| 4 | 可独立扩展 | 新后端按工厂导出，未选择时主库无需其运行环境 | 后端联调 |

## 2. 需求边界

### 2.1 关键概念

| 概念 | 交付物与持有期 |
| --- | --- |
| 对接实例 | 每个 TE 独立创建所选插件实例。一个实例可服务多个本地范围和对端 |
| 受理决定 | `Submit` 按本次输入序列填充 `accepted`。只有 `K_OK` 的下标由该实例继续推进 |
| 完成快照 | `GetTransferStatus` 成功且有值时返回稳定的 `Completion`，可重读至配对的 `FreeBatch` |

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

深色标出 **Transport**。实线表示调用或实现关系，虚线表示通过 Plugin 加载实现。四个后端分别实现 Transport。

| 位置 | 责任 |
| --- | --- |
| 提供方 | 核验本地权限，准备并导出允许交付的原生访问材料。需要对端处理时，按本地记录约束访问 |
| 发起方 | 只判断本后端的可行性，接管后建链、按需导入、分片和执行，汇总原生完成与目的端可见性 |
| 两端 | 独立维护并发、设备上下文、容量、撤权和排空。各实例对自己的原生状态负责 |

### 2.3 协作方职责

| 协作方 | 接口方向与约束 |
| --- | --- |
| 上游 [TransferEngine](详细设计.md#初始化与就绪) | 选择、创建、启动、排空并销毁本实例。加载器不介入请求 |
| 上游 [SegmentManager](SegmentManager详细设计.md) | 提供稳定描述和权限上限，组织整批登记与回滚 |
| 上游 [TransferExecutor](TransferExecutor详细设计.md) | 解析请求和持有访问引用，负责选路、分组、进度、取消和最终结算 |
| 下游协议实现 | 使用各自原生 API，对齐下表职责。无跨后端私有调用 |

| 后端篇 | 原生访问与重点 | 热路径 |
| --- | --- | --- |
| [HIXL](HIXL详细设计.md) | FabricMem 设备归属、引擎绑定与连接更新 | 合并原生任务，逐项交付完成 |
| [SHM](SHM详细设计.md) | FD 交付、映射核验与复用 | 按映射偏移做一次载荷拷贝 |
| [TCP](TCP详细设计.md) | libzmq 消息收发、背压与目的端确认 | 事件循环、消息队列和载荷引用 |
| [UB](UB详细设计.md) | URMA 远端段导入、Jetty 与 JFC | 合批投递、通道复用、完成归并 |

## 3. 典型使用场景（UseCase）

### 3.1 后端接管一个稀疏子集

```mermaid
flowchart LR
    S["SegmentManager"] -->|登记一块主机内存| T["选中的 Transport"]
    X["TransferExecutor"] -->|同批原下标 0、2、4| T
    T -->|三项受理决定，两项最终结果| X
```

| 操作 | 前提 | 成功与失败 |
| --- | --- | --- |
| 登记本地范围 | 该实例已启动 | 复用本地登记，输出允许发布的属性。失败时由 TE 撤销本批新增状态 |
| 提交下标 0、2、4 | 同一批已建批，三项均可执行 | 如果额度只够接管 0、4，`accepted[1]` 对应原下标 2，立即报告 `K_TRY_AGAIN` |
| 查询和回收 | 已收到完整受理结果 | 只查询 0、4。任一查询调用失败都要保留相应引用，禁止提前释放 |

### 3.2 用例总表

| 用例 | 使用者 | 场景 | 对应目标 | 设计响应 | 验收 |
| --- | --- | --- | --- | --- | --- |
| UC1 | 段管理模块 | 登记并使用本地资源 | 1 | [内存和文件注册](#内存和文件注册) | IT1 |
| UC2 | 执行器 | 部分受理、完成和追加 | 2 | [后端批次](#后端批次的创建与回收) | IT2 |
| UC3 | 引擎 | 加载与退出 | 4 | [装配与进度](#装配与进度) | IT3 |

## 4. 方案设计

### 4.1 类图

```mermaid
classDiagram
    class Transport {
        +RegisterBuffer(buffer, mode, attrs) Status
        +Query(batchId, id) Status
        +Submit(batchId, ids, accepted) Status
        +GetTransferStatus(batchId, id, out) Status
        +FreeBatch(batchId) void
    }
    Transport <|-- HixlTransport
    Transport <|-- SHMTransport
    Transport <|-- TCPTransport
    Transport <|-- UBTransport
    Transport ..> BufferDesc : 借用
    Transport ..> FileDesc : 按需支持
    Transport ..> Completion : 交付
    Transport ..> BatchID : 访问实例槽
    Completion --> Effect
```

| 类型 | 创建者与销毁条件 | 直接管理的内容 |
| --- | --- | --- |
| `Transport` 派生类 | 工厂创建，TE 在成功排空和退出后销毁 | 本实例的设备、连接、任务、队列和已发布的终态 |
| `BufferDesc`、`FileDesc` | TE 持有并提供只读访问 | 一笔登记或获准的成员范围 |
| `Completion` | 后端保存，TE 取得快照 | 一项原始请求的结果与目的端影响 |

### 4.2 开发视图

模块声明见 [`transport.h`](../api/transfer_engine/transport/transport.h)。后端接口留在子工程源码中。单元测试统一放在主仓 `tests/ut/transfer_engine/`。

```text
transfer_engine/
├── core/             实例装配与受保护访问器的公共实现
└── transport/
    ├── transport.h   内部后端接口、描述、完成类型与工厂
    ├── hixl/
    ├── shm/
    ├── tcp/
    └── ub/
```

每个实现以自己的源文件和导出声明构建。扩展头文件随源码使用，独立应用只需安装面向用户的头文件。见[插件定义与导出](../plugin/详细设计.md#开发者扩展接口)和[依赖与链接边界](详细设计.md#91-基础依赖与链接边界)。

### 4.3 关键交互

#### UC1 本地登记和 UC2 逐项执行

```mermaid
sequenceDiagram
    participant S as SegmentManager
    participant X as TransferExecutor
    participant T as Transport
    participant D as 原生运行时
    S->>T: RegisterBuffer(BufferDesc, mode, attrs)
    T->>D: 准备本地登记
    alt 登记可用
        T-->>S: K_OK，交付可导出属性
    else 正在准备
        T-->>S: K_NOT_READY，沿用同一记录推进
    else 准备失败
        T-->>S: 保留原错误，由段管理模块协调回滚
    end
    Note over X,T: 下列流程以两端登记可用为前提
    X->>T: Query(batchId, id)
    T->>T: GetRequest，检查整项能力
    T-->>X: K_OK
    X->>T: 首次 AllocateBatch(batchId, requestCount)
    X->>T: Submit(batchId, ids, accepted)
    T-->>X: 未接管项即时报告，已接管项继续
    T->>D: 异步建链、按需导入和投递
    D-->>T: 设备或协议完成，核对可见性
    T->>T: 先保存 Completion 再发布就绪状态
    X->>T: GetTransferStatus(batchId, id, out)
    T-->>X: 返回稳定终态，可反复读取
    X->>T: 无后续提交、接管项均交接且并发使用结束后 FreeBatch
```

后端可以在 `Submit` 返回前完成极短的工作。它先建立任务关联，执行器在受理决定明确后才查询。`Query` 不建链、不取额度，也不能依赖批次私有槽。

#### UC3 启动、并发查询和退出

```mermaid
sequenceDiagram
    participant E as TransferEngine
    participant X as TransferExecutor
    participant T as Transport
    participant S as SegmentManager
    E->>T: Start
    alt 启动失败
        T->>T: 回滚本实例部分初始化
        T-->>E: 返回原错误
    else 已就绪并运行至退出
        E->>T: Drain 停止新接管
        loop 尚有在途或未交付结果
            X->>T: GetTransferStatus
            T-->>X: 查询结果或错误
        end
        X->>T: 等并发调用退出后配对 FreeBatch
        E->>S: 撤权并注销剩余登记
        S->>T: UnregisterBuffer 或 UnregisterFile
        E->>T: 后台 Finalize 阻塞收尾
        T-->>E: 成功可销毁，失败须隔离
    end
```

### 4.4 模块依赖图

```mermaid
flowchart LR
    L["插件工厂"] -->|创建| T["Transport 实例"]
    S["SegmentManager"] -->|RegisterBuffer| T
    X["TransferExecutor"] -->|接管与查询| T
    T -->|调用自身实现| D["原生运行时或系统接口"]
    T -->|GetRequest、GetDeadline| B["批次执行记录"]
```

### 4.5 关键数据结构

本篇定义 **1 个基类、3 个结构体、4 个枚举**。`Bytes` 和 `DescRef` 是别名，`Request`、批次标识及权限枚举来自 TE。字段和英文参数说明集中在[后端完整声明](#54-transport-接口契约)。

| 类型 | 定义与使用范围 |
| --- | --- |
| `Transport` | 通过实例的 `slot_` 访问批次私有记录。槽编号在装配时确定，对其他后端不可见 |
| `BufferDesc` 与 `BufferDesc::Kind` | 起点、长度、`DRAM/HBM`、设备、权限、登记代次、NUMA 提示和后端属性 |
| `FileDesc` 与 `FileDesc::Kind`、`MemberID` | 文件或块设备范围及成员身份。仅在相应存储能力启用时使用 |
| `Completion` 与 `Completion::Effect` | `status` 是数据结果，`bytes` 是可确认字节，`effect` 区分 `UNCHANGED / PREFIX / UNKNOWN`。原生完成回调发布后保持不变 |

[批次记录](TransferExecutor详细设计.md#通过-batchid-取得登记和结果)和原生句柄均为进程内状态。重建实例后重新登记和建链，不恢复旧设备句柄。

### 4.6 组件接口设计

同一份 [C++ 声明](#54-transport-接口契约)约束所有实现。[执行器固定批次记录](TransferExecutor详细设计.md#通过-batchid-取得登记和结果)，后端访问器可以按原下标取得已解析的登记。开发者在派生类中通过下列受保护的接口取得资料。

| 调用 | 读取和修改对象 | 合法窗口 |
| --- | --- | --- |
| `GetRequest(batchId, id)` | 原始请求引用、可空的本地登记指针和目标描述引用 | 从 `Query` 起可用。未登记普通 DDR 的本地登记指针为空，`Request::source` 仍是载荷地址。未接管项不可留存引用 |
| `GetDeadline(batchId, id)` | 本进程单调时钟截止点 | 建链和投递共用。原生接口要求相对时间时按当前时刻折算，不能把时钟值发送给对端解释 |
| `SetBatchData<T>(batchId, data)` | 将私有状态安装到本实例的槽位 | 仅在本实例的 `AllocateBatch` 中安装一次。无需私有数据时可使用默认实现 |
| `GetBatchData<T>(batchId)` | 借用已安装的同类型状态 | 建批成功后至 `FreeBatch` 清理期间。`Query` 可能早于建批，不能读取该槽 |

## 5. 对外接口

### 5.1 调用接口

上游只有 TE 内部模块。开发者从 [Transport 基类声明](#54-transport-接口契约)实现所需的虚函数，在实现文件中[导出插件](../plugin/详细设计.md#开发者扩展接口)。下例沿用 UC2 的原下标，`accepted` 与当次传入的 `ids` 等长。

| 调用次序 | 示例输入和输出 | 执行器动作 |
| --- | --- | --- |
| 1 | `Query(b, 0)`、`Query(b, 2)`、`Query(b, 4)` 可行。`AllocateBatch(b, 5)` 成功 | 5 是原请求总数，每个后端实例独立建批 |
| 2 | `Submit(b, {0, 2, 4}, accepted)` 成功，逐项状态为 `K_OK, K_TRY_AGAIN, K_OK` | 结算下标 2 的队列拒绝，只推进 0、4 |
| 3 | `GetTransferStatus(b, 4, out)` 成功且有值，0 仍无结果 | 接收 4 的执行结果，保留 0 的访问引用。查询成功和执行成功分别判断 |
| 4 | 下标 0 已终结，无后续投递，相关并发访问均已退出 | `FreeBatch(b)` 恰好一次。用户仍可从 TE 的记录读取结果 |

表中数字为 `RequestID` 的下标值。实际调用使用强类型标识。整次提交失败、追加提交及取消竞争见下方契约。

### 5.2 部署与初始化参数

TE [选择实现并加载插件](详细设计.md#传输后端的选择与启动)，工厂接收解析后的私有配置并创建实例。传输插件与主库使用匹配的 ABI。设备运行库由所选后端的运行环境提供。未启用后端的依赖缺失不影响本实例启动。

### 5.3 环境变量

基类不增加环境变量。运行库选项和设备约束见各后端的第 5 章。

### 5.4 Transport 接口契约

`Transport` 是面向具体传输协议的异步执行接口。一个实例可服务多块内存、多个文件和多个对端。每个实例独立处理原生登记、连接、任务调度、合批、分片和完成确认。TE 负责选路、批次管理、执行进度检查和结果归并。

**在现有读写契约内，新增协议只需实现并导出独立的后端。** TE 按固定顺序调用 `Query`。后端只判断自身能否执行本次操作，无需声明优先级。后端之间不相互调用，也不读取彼此的私有状态。例如，只能将文件读入 DRAM 的后端在这一步结束后交付结果，由 TE 决定是否继续发送或拷入设备。

| 阶段 | 必须实现 | 可选实现与默认行为 |
| --- | --- | --- |
| 实例管理 | `Start`、`Drain`、`Finalize` | 启动失败由当前实例回滚 |
| 资源准备 | `RegisterBuffer`、`UnregisterBuffer` | `RegisterFile` 和 `UnregisterFile` 成对覆盖，默认不支持 |
| 传输执行 | `Query`、`Submit`、`GetTransferStatus` | `Cancel` 默认不支持独立取消 |
| 批次管理 | TE 保证调用配对 | `AllocateBatch` 默认成功，`FreeBatch` 默认空操作。需要私有状态时可按需覆盖 |

[装配](#装配与进度) · [后端批次](#后端批次的创建与回收) · [请求访问](#资源描述位置和有效期) · [选路](#query-只读判断候选区间) · [注册](#内存和文件注册) · [提交](#submit-逐项接管) · [状态查询](#gettransferstatus-读取终态) · [退出](#取消注销与停机)

后端声明位于 `datasystem::v2`。`BatchID`、`RequestID`、`Request` 和 `Permission` 取自 [TE 公开声明](详细设计.md#transferengine-公开声明)。后端使用 `datasystem::Status`，接口不暴露厂商类型。插件构建和导出见[插件契约](../plugin/详细设计.md#5-对外接口)。

<details>
<summary>Transport 的 C++17 声明、默认实现及受保护的访问器</summary>

```cpp
#pragma once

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

#include <datasystem/transfer_engine.h>
#include "plugin/loader.h"

namespace datasystem::v2 {

using Bytes = std::vector<std::byte>;
enum class MemberID : uint32_t {};

// Only the resolved, authorized ranges are visible to the backend.
struct BufferDesc {
    enum class Kind { DRAM, HBM };
    uint64_t address, length;
    Kind kind;
    int32_t device;
    bool local, readable, writable;
    uint64_t generation;

    /// @param[in] offset Byte offset within this registration.
    /// @param[in] bytes Number of bytes being accessed.
    /// @return A host NUMA hint if available.
    std::optional<int32_t> NumaNode(uint64_t offset, uint64_t bytes) const;
    /// @param[in] backend Registered backend name.
    /// @return Borrowed metadata or nullptr if absent.
    const Bytes *Attributes(const std::string &backend) const;
};

// Existing file and block extension. No storage policy is part of Transport.
struct FileDesc {
    enum class Kind { FILE, BLOCK_DEVICE };
    Kind kind;
    SegmentID segmentId;
    MemberID memberId;
    uint64_t capacity, baseOffset, alignment;
    bool local, readable, writable;
    uint64_t generation;

    /// @param[in] backend Registered backend name.
    /// @return Borrowed metadata or nullptr if absent.
    const Bytes *Attributes(const std::string &backend) const;
};

using DescRef = std::variant<std::reference_wrapper<const BufferDesc>,
                             std::reference_wrapper<const FileDesc>>;

// A stable terminal result. No further access to the two data ranges is possible.
struct Completion {
    enum class Effect { UNCHANGED, PREFIX, UNKNOWN };
    Status status;   // The transfer result, including the original error if any.
    uint64_t bytes;  // Confirmed bytes, never greater than Request::length.
    Effect effect;   // Destination effect, independent of READ or WRITE.
};

// One instance belongs to one engine. All normal operations are thread-safe.
// No plugin exception may cross this boundary. Only Finalize waits for shutdown.
class Transport {
public:
    virtual ~Transport() = default;

    /// Initialize this instance. Undo partial initialization on failure.
    /// @return OK when ready, otherwise the startup error.
    virtual Status Start() = 0;

    /// Register or reuse one local range. Never retain the output pointer.
    /// @param[in] buffer Stable local range and actual local access rights.
    /// @param[in] mode Maximum access granted to remote callers.
    /// @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
    /// @return OK if ready, K_NOT_READY while preparing, or the actual error.
    virtual Status RegisterBuffer(const BufferDesc &buffer, Permission mode,
                                  Bytes *attrs = nullptr) = 0;

    /// @param[in] buffer Original local registration.
    /// @return OK once detached, K_NOT_READY while busy, or the actual error.
    virtual Status UnregisterBuffer(const BufferDesc &buffer) = 0;

    /// @param[in] file Resolved storage member and effective rights.
    /// @param[out] attrs Backend attributes for publication. Pass nullptr to skip export.
    /// @return OK if ready, K_NOT_READY while preparing, or the actual error.
    virtual Status RegisterFile(const FileDesc & /*file*/, Bytes * /*attrs*/ = nullptr)
    {
        return Status(K_NOT_SUPPORTED, "File registration is unsupported");
    }

    /// @param[in] file Original member registration. Preserve the data and space.
    /// @return OK once detached, K_NOT_READY while busy, or the actual error.
    virtual Status UnregisterFile(const FileDesc & /*file*/)
    {
        return Status(K_NOT_SUPPORTED, "File unregistration is unsupported");
    }

    /// Test the entire range without registering, connecting, reserving or issuing I/O.
    /// @param[in] batchId Engine batch. No private batch state is required.
    /// @param[in] id Original request index.
    /// @return OK if eligible, K_NOT_SUPPORTED if ineligible, or a specific error.
    virtual Status Query(const BatchID &batchId, RequestID id) const = 0;

    /// Prepare bookkeeping before the first submission to this instance.
    /// @param[in] batchId Engine batch, unique for the lifetime of the call sequence.
    /// @param[in] requestCount Size of the original batch, not a capacity reservation.
    /// @return OK if ready. On failure, undo partial work. No FreeBatch will follow.
    virtual Status AllocateBatch(const BatchID & /*batchId*/, size_t /*requestCount*/)
    {
        return Status::OK();
    }

    /// Decide admission without waiting for connections, device progress or queue space.
    /// @param[in] batchId Prepared batch. Subsequent submissions may add new IDs.
    /// @param[in] ids Distinct original indices assigned to this instance for this call.
    /// @param[out] accepted One decision per input, in input order. OK transfers responsibility.
    /// @return OK for a complete decision vector. A call error means none were accepted
    ///         by this call and accepted is empty. Previous calls are unaffected.
    virtual Status Submit(const BatchID &batchId, const std::vector<RequestID> &ids,
                          std::vector<Status> &accepted) = 0;

    /// Read a non-consuming snapshot. Never wait for completion.
    /// @param[in] batchId Prepared batch.
    /// @param[in] id Original index accepted by this instance.
    /// @param[out] out Empty if pending or on query error. Otherwise a stable final result.
    /// @return OK for a valid snapshot, including pending or a failed transfer.
    ///         A query error never proves that data access has stopped.
    virtual Status GetTransferStatus(const BatchID &batchId, RequestID id,
                                     std::optional<Completion> &out) = 0;

    /// @param[in] batchId Prepared batch.
    /// @param[in] id Original index accepted by this instance.
    /// @return OK acknowledges intent only. Query the actual result separately.
    virtual Status Cancel(const BatchID & /*batchId*/, RequestID /*id*/)
    {
        return Status(K_NOT_SUPPORTED, "Individual cancellation is unsupported");
    }

    /// Release private bookkeeping after all results are collected and calls have left.
    /// @param[in] batchId Batch successfully prepared on this instance.
    /// The engine drops the private data after this hook, even for an empty batch.
    virtual void FreeBatch(const BatchID & /*batchId*/) noexcept {}

    /// Stop admitting new work. Keep progress, status, cancellation and cleanup available.
    /// @return OK once draining has started, otherwise the actual error.
    virtual Status Drain() = 0;

    /// Join workers and callbacks after all batch and registration cleanup.
    /// @return OK if safe to destroy, otherwise the shutdown error.
    virtual Status Finalize() = 0;

protected:
    /// @param[in] batchId Batch currently being queried or submitted.
    /// @param[in] id Original index assigned to this call.
    /// @return Borrowed request, optional local registration and required target descriptor.
    static std::tuple<const Request &, const BufferDesc *, DescRef>
    GetRequest(const BatchID &batchId, RequestID id);

    /// @param[in] batchId Batch currently being submitted.
    /// @param[in] id Original index assigned to this call.
    /// @return Local monotonic cutoff fixed at admission. max() means unlimited.
    static std::chrono::steady_clock::time_point GetDeadline(const BatchID &batchId, RequestID id);

    /// @param[in] batchId Batch currently being allocated.
    /// @param[in] data Non-null private state. Install once with one type per implementation.
    template <class T>
    void SetBatchData(const BatchID &batchId, std::shared_ptr<T> data)
    {
        Install(batchId, std::move(data));
    }

    /// @param[in] batchId Prepared batch, still valid during FreeBatch.
    /// @return Borrowed state of the exact installed type. Never use in Query.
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

struct TransportFactory : plugin::Factory<Transport, const std::string &> {
    static constexpr auto id = "datasystem.transport/1";
};

} // namespace datasystem::v2
```

</details>

**状态与持有期。** 除 `FreeBatch` 外，虚函数均以 `Status` 报告调用结果，保留原始错误与阶段，不向外抛异常。`accepted[j]` 表示逐项受理，`Completion::status` 表示执行结果。TE 持有输入和输出容器，后端不能在返回后引用这些容器、其中的元素或输出指针。可选的 `attrs` 由 TE 提供。后端只能通过受保护的访问器取得当前请求和本实例的执行记录。

#### 装配与进度

每个独立 Transport 编译成一个 `.so`。开发者在实现文件中用 [`DS_EXPORT_PLUGIN`](../plugin/详细设计.md#开发者扩展接口) 导出实现类。TE 依据内置索引的实现名匹配配置、`BufferDesc::Attributes` 和 `FileDesc::Attributes`。工厂创建时接收私有参数，框架不代替 TE 启动后端。应用无需构造或传入后端对象。

同一 HIXL 插件管理 HCCS、RoCE、UBoE 等内部链路。插件随包交付不代表所有运行环境都要安装它的设备依赖。TE 核心、Python 扩展与公共入口都要避免通过直接或间接链接强制引入未选插件的运行库。

| 接口 | 装配职责 | 结果和调用方动作 |
| --- | --- | --- |
| `TransportFactory::Create(configJson, out)` | 通过导出声明生成创建入口。实现保存所需配置，返回本 TE 独有、尚未启动的实例 | 成功时由 TE 接管 `unique_ptr`。失败时不交付实例，不影响同一工厂的其他调用 |
| `Start()` | 由 TE 在装配期间调用一次。初始化设备上下文、工作线程、队列和完成通知，准备好接收查询和资源注册 | `K_OK` 后方可调度。失败时清理该实例并向 TE 返回原始错误。启动期任一选中的后端失败时，所属 TE 的初始化失败，其他 TE 实例不受影响 |

同一实例的线程安全由后端保证，包括同批不同下标的追加提交、并发查询及取消竞争。需要设备上下文的操作由插件安排在合适的线程。只有 `Transport::Finalize` 可以阻塞等待退出。其余接口不得等待设备完成、建链、队列空位或其他在途访问排空。耗时的登记准备按[注册契约](#内存和文件注册)异步推进。

TE 的状态查询集合仅包含已接管且尚未结算的项。执行器轮转活跃批次和未决下标，限制每轮检查量，避免慢请求占满推进线程。无任务时可以休眠，存在未决工作时须继续推进。后端可用事件、原生完成队列或有界的非阻塞查询推进任务。设备回调只更新插件状态，用户 `Wait` 不直接查询设备。

#### 后端自定义指标

`Transport` 基类为每个实例管理独立的指标存储。后端只登记自身可观测的原生指标。TE 负责统计投递次数和逻辑请求结果。两者通过同一个 `GetMetrics()` 快照交付。没有原生指标的实现无需增加代码。创建参数、虚函数表和 Plugin 导出声明均保持不变。

1. 在 `Start()` 中按名称和类型注册指标，保存基类返回的类型化句柄。初始化失败时随实例清理。插件库和工厂可在进程内复用，指标值不跨实例共享。
2. 在原有观测位置通过句柄执行 `Inc()`、`Set(value)` 或 `Observe(value)`。更新路径不按字符串查表，不访问宿主的全局指标槽，不等待设备。并发更新和快照读取由基类的指标存储同步。
3. TE 读取快照时按插件名分组。读取期间保持实例及指标存储有效，返回值独立于插件生命周期。快照只读已记录的值，不触发设备查询或新的插件加载。

下例是观测位置的伪代码。`metrics_`、注册方法与句柄名只说明内部统计行为，具体的指标存储与访问接口待实现时细化。扩展者不应依赖这些名称。

```text
// HIXL: register once in Start(), then increment once per native read call.
readRequests_ = metrics_.RegisterCounter("hixl_rh2d_read_request_total");
// At the native read call site, even if multiple requests were merged:
readRequests_.Inc();

// UB: register once in Start(), then sample the in-flight WR count.
inflightWr_ = metrics_.RegisterHistogram("urma_inflight_wr_count");
// At the existing observation point:
inflightWr_.Observe(inflightCount);
```

例如，同一批次包含一次 64 KiB 的 UB 写和两次 32 KiB 的 HIXL 读。若 UB 拆成两条 WR，HIXL 把两次读合为一次原生调用，全部成功后，TE 统计一批、三项成功和 128 KiB 有效载荷。UB 观察两条 WR，HIXL 统计一次原生读取。分片、合批和安全回退不会改变原始请求数。

#### 后端批次的创建与回收

TE 以批次和具体的 Transport 实例为单位配对管理私有状态。`Query` 可以在建批前调用。首次实际选中并准备提交时，TE 调用 `AllocateBatch(batchId, requestCount)`。`requestCount` 是原始输入数组大小，给出可用下标的上界。下标稀疏时，插件可以先准备轻量索引，实际任务按受理量创建。此时不预占发送通道、设备队列或业务内存。

| 条件 | TE 的责任 | 插件的责任 |
| --- | --- | --- |
| 同一组合的首次并发提交 | 合并为一次初始化，完成后才允许 `Submit` 访问该槽 | 准备批次级记录，失败时回滚本次初始化 |
| 建批失败 | 丢弃临时槽，对受影响的项返回错误。本批在该实例上不再提交，不调用 `FreeBatch` | 不留设备访问或异步工作。其他实例已接管的项不受影响 |
| 建批成功 | 可多次提交不同原下标。即使全拒绝、取消或停机，最终也调用一次 `FreeBatch` | 只为已接管项保存可查询结果。当前在途数归零时仍可能收到追加提交 |
| 整批执行结束 | 确定不会再提交、全部已接管结果已交接且相关调用已退出，逐实例调用 `FreeBatch` 并清空私有槽 | 不阻塞等待设备。后台若仍需使用内部对象，须独立持有，不能继续引用槽、登记或用户内存 |

**私有数据如何关联。** TE 在装配时为实例分配紧凑下标。批次执行记录中的槽数组在提交前固定容量，实际数据按需创建。基类按本实例下标直接访问对应槽。写入时移交一份所有权，读取时取得借用引用，无需按请求构造映射表或复制共享句柄。插件在本实例中固定使用同一私有类型。禁止从槽内强引用所属 `BatchID`，避免循环持有。若状态可随槽析构，`FreeBatch` 可沿用默认实现。

```cpp
/// @param[in] batchId Engine batch assigned to this backend.
/// @param[in] requestCount Upper bound on original request indices.
/// @return OK once the private record is installed.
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

#### 资源描述、位置和有效期

`Query` 和 `Submit` 通过基类非虚函数取得同一份请求及其登记。编号仅限本次分派的下标。该访问器按批次记录直接取值，无需回查地址索引。

```cpp
auto [req, source, target] = GetRequest(batchId, ids[j]);
```

`req` 是借用的 `const Request &`，`source` 是本地登记的只读指针。仅未登记的普通发起方 DDR 允许空指针，TE 不为它另建描述。`target` 使用 `DescRef` 引用内存或存储的授权记录，始终存在。`std::reference_wrapper` 通过 `.get()` 取得原对象。异步插件在 `Submit` 返回前保存所需字段，不能保留请求引用或靠批次句柄再次取得已结算的执行信息。

| 字段 | 含义 |
| --- | --- |
| `BufferDesc.address / length` | 内存描述覆盖的起始地址和字节数。`kind` 与 `device` 描述介质和设备，无关联设备时为 -1 |
| `BufferDesc.NumaNode(offset, bytes)` | 查询[主机内存的 NUMA 提示](Platform详细设计.md#主机内存的-numa-提示)。跨节点时取重叠最多的单个桶。后端可按分片查询。无效范围、未知位置或非主机内存返回空 |
| `FileDesc.kind` | 由 TE 从已核验的登记解析。单对象文件与容器文件均为 `FILE`，NVMe 命名空间为 `BLOCK_DEVICE`。访问协议和分配策略不参与资源分类 |
| `FileDesc.segmentId / memberId` | 当前 TE 实例的段引用和段内文件或块设备成员。`memberId` 仅供本地后端使用，跨进程传递的文件编号来自 `Location::File` 的 `fileId`。`FileDesc` 对应整个成员，同一登记代次和访问范围内的多个区间可共用一份描述 |
| `capacity / baseOffset / alignment` | 成员可寻址字节数、成员在底层文件或设备中的起点、基础字节对齐。额外的设备约束由后端在 `Query` 内部核验 |
| `local / readable / writable` | 资源在本步执行节点能否本地解析、是否可读、是否可写。本地缓冲按实际访问能力填写，对端内存描述按 `OpenSegment` 确认的权限填写。在执行节点可直接打开的共享文件或可直接访问的 NVMe-oF 命名空间也标记为 `local = true`。`READ` 要求 `target` 可读、`source` 可写，`WRITE` 则相反 |
| `generation` | 本地登记或远端授权描述的代次，结合所属实例及地址域或段发布实例判断有效性。未登记的请求缓冲不能凭此字段复用注册或导出凭据。业务分配代次由宿主独立校验 |
| `Attributes(backend)` | TE 按注册的后端名称提供只读属性，缺少时返回 `nullptr`。本地属性可描述地址域、分配来源、设备上下文或文件访问依据。远端内存属性保存经核验的对端实例、授权版本和该后端准备访问所需的凭据。字节串与记录同寿命，进程私有句柄不能跨进程传递 |

**访问权限与业务引用。** 打开段时确认各范围的读写权限。宿主交付地址或 `Location` 前持有原分配，将本次访问限定在对应对象范围内。撤销授权不能证明已经受理的访问结束。TE 和执行端在受理时校验登记、发布实例、授权有效性和范围，取得传输引用。共享登记可以大于本次授权。后端仅可访问操作指定的字节，扩读或读改写若超出授权须另行获得许可。TE 持有本次传输所需的登记和执行资源，至该项终态保证不再访问请求范围。在 DataSystem 中，Worker 独立跟踪业务引用并决定何时调用 `Free`。

**描述稳定性。** TE 为记录提供稳定地址。未登记缓冲由应用保持有效，后端不得跨请求缓存原地址。只做查询时至少覆盖本次调用。本地内存或文件注册成功或进入准备中后，TE 保持同一份记录及其依赖有效，直至该后端完成对应注销或准备失败且已回滚。远端内存描述由 TE 的段记录持有，已受理的操作保留其使用的只读版本至终态。刷新时发布新的只读记录，旧记录单独排空。后端缓存原生句柄时须独立核验身份和代次，不得跨操作保留已失效的描述指针。跨进程重新构造记录，不能用进程内指针、裸地址、文件句柄数值或单独的 `MemberID` 识别旧资源。

**地址和偏移。** 请求保留发起方实际地址、目标的发布地址或存储成员内的绝对字节偏移。TE 已核验访问范围。后端按具体设备接口使用绝对位置或换算相对偏移。做减法前先检查起点下界。

| 位置 | 相对偏移 | 执行时使用的位置 |
| --- | --- | --- |
| 已登记的发起方内存 | `uintptr_t(req.source) - source->address` | 直接使用发起方地址，或相对真实设备注册基址换算 |
| 目标内存 | `req.targetOffset - remote.address` | 单边传输使用发布地址，SHM 使用本地映射基址与块内偏移 |
| 目标文件或设备 | `req.targetOffset - file.baseOffset` | 文件内绝对偏移为 `req.targetOffset`，块设备按原生粒度换算 |

两端分别检查 `length > 0`、`offset <= size` 和 `length <= size - offset`。内存的 `size` 取 `length`，文件的 `size` 取 `capacity`。再检查授权子区间、实际地址加法溢出、对齐和原生参数宽度。

#### Query 只读判断候选区间

`Query(batchId, id)` 返回 `Status`。后端通过 `GetRequest` 只读检查整项请求的方向、两端描述、地址、长度、对齐和当前部署条件。允许在本地准备完成前查询。禁止在查询时建链、注册、导入、预留额度、发起 I/O 或修改登记。

| 结果 | 后端判断 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 能执行完整操作，包括后端内部所需的分片。当前不必有空闲队列或现成连接 | 内存直传选中该后端，停止查询。是否接管以 `Submit` 的逐项结果为准 |
| `K_NOT_READY` | 缺少本地注册后才能取得的静态信息，例如文件系统能力 | 仅补充无需对端建链的本地信息后复查。仍无法判断时排除该路径，不循环探测 |
| `K_NOT_SUPPORTED` | 该后端无法在当前方向、布局或部署约束下完成整项操作 | 排除该候选，尝试同一授权位置的其他可行后端 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 参数越界、权限不足或授权记录已失效 | 终止该项或交由宿主刷新位置，禁止以换后端绕过校验 |

**未登记的本地缓冲。** SHM 和普通 TCP 通过 `Query` 判断能否直接访问原地址。TE 不对原地址调用 `RegisterBuffer`。调用方若改用已登记的收发区，TE 以该实际区间查询候选后端，各后端独立校验登记与访问条件。

**长度和对齐由后端核验。** 后端按实际起点和长度判断内部各片能否执行，包括尾片。若整项超过单条设备命令的上限，但可在后端内部分片完成，仍返回 `K_OK`。若无法覆盖完整区间，返回 `K_NOT_SUPPORTED`。TE 不拆短请求重试，也不拼接不同后端完成同一笔内存直传。

**直达能力。** 声明直达的路径须对整个请求范围保证直达。例如同一文件的不同长度可能触发不同的 [cuFile 兼容路径](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/usage.html)。无法保证时返回 `K_NOT_SUPPORTED`。显式多步传输仅在宿主已提供合适的中转区时可选，后端不得为业务隐式分配中转池。

多步路径须使用同一块实际中转缓冲验证相邻两步。先确认读盘后端能写入该缓冲、网络后端能读出该缓冲，再开始该窗口的读盘。只验证两端都支持 DRAM 无法证明缓冲可共用。

#### 内存和文件注册

本地内存在 [RegisterMemory](SegmentManager详细设计.md#登记和注销已有内存) 阶段自动识别候选后端。TE 首次调用 `Transport::RegisterBuffer` 时即传入本批的对端权限上限，后续请求复用登记结果。

**内存注册只作用于本地。** 提供方和访问方各自注册本实例需要登记的内存。`RegisterBuffer` 和 `UnregisterBuffer` 的输入必须满足 `buffer.local == true`。原生注册句柄留在所属进程，控制面只交换获准导出的凭据。

**本地访问能力与对端权限。** 本地 `BufferDesc` 的 `readable` 和 `writable` 描述当前进程的实际访问能力。`mode` 限定后端可以向对端授予的最大权限。后端在原生注册和导出凭据时均须遵守该上限。`attrs == nullptr` 仅省略本次导出。推进准备中的注册或稍后补取发布凭据时，TE 传入同一描述和原权限，后端复用原有注册。变更权限须先成功注销再登记。

例如 SDK 将可读写接收区按 `WRONLY` 登记。SDK 侧的调用为 `transport.RegisterBuffer(buffer, Permission::WRONLY, &attrs)`。本地 `readable` 和 `writable` 都为真。Worker 打开授权段后，对应远端描述仅 `writable` 为真。Worker 可执行 `WRITE`，尝试 `READ` 时在投递前被拒绝。写回成功后 SDK 可以读取接收区。

**远端描述随请求解析。** `OpenSegment` 核验并缓存对端发布的描述。收到请求后，TE 根据 `targetId` 和目标地址找到对应的授权范围。`Query` 和 `Submit` 使用 `GetRequest` 取得同一版本的只读描述。远端无需在本地调用 `RegisterBuffer`。选中的后端接管后按需建链和导入。

| 接口与场景 | 后端实现要求 |
| --- | --- |
| `RegisterBuffer(buffer, mode, attrs)`，本地内存 | 按本地范围、设备上下文和对端权限上限取得或复用原生注册。无需物理登记时仍须验证所需访问能力 |
| `RegisterFile(file, attrs)`，文件或块设备 | 核验成员映射和访问依据，准备可复用的成员记录。原生句柄可在执行时按需取得。导入时校验对端实例、代次和属性。本机无法直接访问的私有盘由持盘方注册和执行 |
| `UnregisterBuffer(buffer)`、`UnregisterFile(file)` | 分别撤销该描述的准备工作或已取得的访问能力，遵循[取消、注销与停机](#取消注销与停机)的排空要求。两类资源独立注销 |

TE 根据存储登记解析具体位置时，在本实例的段内创建或复用成员记录，为新成员分配 `MemberID`。`Transport::RegisterFile(file, attrs)` 为已有成员准备访问凭据。空间分配独立由持盘方管理。同一成员登记可跨区间复用，每次操作仍须核验授权。后端关闭空闲句柄后可凭有效记录重新准备访问，TE 无需为此重新调用 `RegisterFile`。两份文件共用同一块 HBM 时，注销其中一份文件不影响另一份文件或 HBM 的注册。

**导出。** 两个注册接口通过可选出参 `attrs` 返回可发布的后端属性。对端通过相应描述的 `Attributes(name)` 读取这些属性。仅本地使用时省略。提供方需要发布时传入 `&attrs`，成功后覆盖写入供控制面分发的后端描述，无附加数据时写空字节串。已注册资源首次需要导出时可补取描述，复用原生登记。控制面按授权分发。若原生凭据会授予更大的范围或更多权限，后端须使用满足约束的受限凭据或受信执行路径。无合规方式时不发布该直访能力。明确拒绝授权后不得改走其他路径绕过限制。

| 注册状态码 | 状态和后续动作 |
| --- | --- |
| `K_OK` | 本实例可使用该记录。重复注册同一记录保持幂等，只需一次对应的注销 |
| `K_NOT_READY` | 后端保留准备状态。TE 用原记录及相同导出要求重试，后端只推进原工作。放弃时调用对应的注销接口 |
| `K_TRY_AGAIN` | 本次未接管准备工作，TE 可在预算内退避重试 |
| 其他失败 | 回滚本次新增状态，已有可用记录不受影响。格式或类型不支持返回 `K_NOT_SUPPORTED`，失效返回 `K_NOT_FOUND`，越权返回 `K_NOT_AUTHORIZED`，参数非法返回 `K_INVALID` |

对内存登记，仅明确的 `K_NOT_SUPPORTED` 可以按能力不支持处理。原生注册失败须返回原始错误，由 TE [整批回滚](SegmentManager详细设计.md#登记和注销已有内存)。非成功返回时不得使用导出结果。后台准备不能持有 `attrs` 指针。撤销中的记录不再接受新的注册或提交。独立授权的撤销先停止相关新访问并满足必要的硬件撤权条件，不能直接注销仍被其他访问使用的物理登记。

#### Submit 逐项接管

`Submit(batchId, ids, accepted)` 接收一个已准备好的批次和一组互不重复的原下标。后端通过 `GetRequest` 读取请求和描述，复核有效性并保存必要的执行字段。目标为远端内存时，在实际投递前完成原生导入。本地仅[未登记的普通 DDR](SegmentManager详细设计.md#发起方缓冲的登记要求)可由同机 SHM 或普通 TCP 直接访问。若宿主显式准备了已登记发送区，`Request.source` 指向实际发送区。

**并发首次建链。** 选中的 Transport 根据对端实例、设备上下文和通道要求判断哪些操作可以共用连接。对通过校验且有受理额度的操作，`Submit` 填写 `accepted[i] = Status::OK()`，无需等待握手。首项触发异步建链，后续兼容的操作加入同一次建链，TE 通过 `GetTransferStatus` 读取各项终态。受理额度不足时，未接管项返回 `K_TRY_AGAIN`。后端自行决定一次建链需要创建的硬件队列数量。

**有限时限的受理条件。** 对 `timeoutUs > 0` 的操作，后端必须能在到期时停止新投递，并在有限时间内确认旧访问已结束或已可靠隔离，无法再触及原范围。无法满足时，在接管前对该项返回 `K_NOT_SUPPORTED`。同步与异步遵循相同规则，单独取消的能力可选。若异常故障导致无法确认访问结束，须隔离相关资源、保留引用并上报，禁止仅凭等待时长交付终态。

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

### 5.5 后端适配

后端只处理本实例能直接执行的操作。内存后端实现缓冲登记和内存搬运即可。存储后端还需实现文件注册与注销，负责内存和文件之间的传输。两者共用[Transport 契约](#54-transport-接口契约)的逐项接管和完成规则。

[内存后端](#内存后端) · [SHM](SHM详细设计.md#shm-建链与一次拷贝) · [GDS、SPDK 与文件 I/O](#ssd-与块设备) · [地址换算](#ub-与-hixl-共用的地址换算) · [UB 与 URMA](UB详细设计.md) · [HIXL](HIXL详细设计.md)

#### 内存后端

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

#### SSD 与块设备

存储场景保留既有接口与换算示例，具体后端的落地和验收另行安排。

<details>
<summary>展开文件、块设备与直读路径的适配约束</summary>

`GetRequest` 返回的目标描述引用 `FileDesc` 时，`READ` 将选定成员的数据读到本地内存，`WRITE` 从本地内存写入该成员。后端使用已确认的段发布实例、成员、资源代次及本地文件或设备上下文。`Transport::RegisterFile` 只准备读写所需的本地资源。后端按 `FileDesc` 执行 I/O，无需接入 `StorageAllocator`。注销时仅释放登记引用和后端资源。业务版本发布和可选持久化独立处理。

##### 文件与设备句柄的复用

TE 管理 `FileDesc` 的登记与注销。**每个 Transport 自行决定原生句柄何时获取、共享、缓存和释放。** 例如，同机直写时即使 Worker TE 从未打开该文件，SDK 进程中的后端也必须独立满足以下约束。

| 资源条件 | 后端可以采用的策略 | 回收条件 |
| --- | --- | --- |
| 登记期间可能被删除的文件，包括单对象文件和动态容器文件 | 按需打开，重叠执行的操作可共享句柄 | 后端在报告最后一项在途操作的终态前，释放会阻碍文件回收的引用，包括文件描述符和设备对文件的注册 |
| 明确保证登记期间一直有效的文件，例如固定容器文件 | 跨请求复用句柄，也可在空闲时提前关闭 | 注销时释放该记录的引用。归还文件中的某个区间不会注销整个文件 |
| NVMe 或 NVMe-oF 命名空间 | 复用已验证的设备上下文、控制器和队列 | 归还某个区间不要求断开连接。注销时释放本记录的引用，其他成员可继续使用共享资源 |

**判断依据。** 若存储提供方明确保证某个文件在登记期间持续有效，TE 可通过 `FileDesc::Attributes` 将这一条件传给执行端后端。后端自行选择缓存策略。没有这项保证时按动态文件处理。仅凭文件名、容器布局或 `FileDesc` 仍然有效，无法推断文件可以长期保持打开。重新打开或复用时仍须核验成员映射、登记代次与访问权限。块设备还须核对命名空间身份。

**并发与异常。** 后端须协调句柄复用与最后一次释放。动态文件在仅完成登记、提交被拒绝或准备被放弃时也不得留下阻碍回收的空闲引用。尚有并发操作时，只结束本次操作的使用。最后一项被取消、超时或失败时，同样要完成必要的清理再通过 `GetTransferStatus` 交付终态。关闭原生句柄不改变其他文件的登记，也不触发业务空间归还。

**成员记录退出。** TE 可以在成员闲置时通过 `UnregisterFile` 回收登记记录，避免动态文件的元数据持续增长。后端即使已关闭原生句柄，也要完成该记录的注销。实例注销时排空其余记录。后续访问仍有效的文件时，TE 可按需重新解析和登记。

##### 位置换算

同一文件成员中的多笔分配共用 `FileDesc`。假设 `baseOffset = 4 MiB`，对象从文件内 12 MiB 处开始。读取对象内偏移 64 KiB 处的 8 KiB 时，`Request.targetOffset = 12 MiB + 64 KiB`。后端按 `Request.targetOffset - FileDesc.baseOffset` 计算窗口内偏移，得到 `8 MiB + 64 KiB`。使用文件绝对坐标的接口直接传入 `12 MiB + 64 KiB`。若目标是具有相同字节坐标的 NVMe 命名空间，逻辑块大小为 4 KiB，则起始 LBA 为 3088，块数为 2。

对已登记的 GPU 缓冲，若 GDS 后端在自己的设备记录中查到实际注册基址 G，`BufferDesc.address = G + 128 KiB`，请求起点相对登记地址再偏移 4 KiB，则传给 cuFile 的基址仍为 G，缓冲偏移为 132 KiB。文件偏移单独计算。

##### NVMe-oF 直读示例

**由节点 A 管理远端命名空间。** A 上的应用调用 `StorageAllocator::Create` 创建 `NVME` 实例 `storage`，管理经 NVMe-oF 可达的命名空间窗口。应用将 `storage.Describe()` 登记到 A 的 TE，使用 `LOCAL_SEGMENT` 访问。远端只需提供存储服务。若窗口由 Worker 的分配器管理，则由 Worker 登记，SDK 通过 `OpenSegment` 取得 `workerSeg`，直连设备时也沿用该句柄。

**从已写入的区间回读。** 应用用 `StorageAllocator::Allocation allocation` 接收 `storage.Allocate(bytes, allocation)` 的结果，写入后保留这笔分配。示例从分配内偏移 64 KiB 处读取 8 KiB。调用前已核验分配有效、至少写入 72 KiB、偏移加法不溢出，且 `dst` 指向至少 8 KiB 的已登记 DDR 或 HBM 缓冲。`ReadRemote` 是应用侧示例函数，传给 TE 的只有请求。

```cpp
// Register once during setup. Return the first error to the caller.
Status Setup(TransferEngine &te, const StorageAllocator &storage, void *dst, size_t size)
{
    auto status = te.RegisterStorage(storage.Describe());
    if (!status.IsOk()) {
        return status;
    }
    return te.RegisterMemory({{dst, size}});
}

// Read 8 KiB starting 64 KiB into a previously written allocation.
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

##### 原生接口适配

| 后端 | 文件注册和提交 | 完成与异常 |
| --- | --- | --- |
| [io_uring](https://man7.org/linux/man-pages/man3/io_uring_prep_read.3.html) | 引用本机 fd 或已登记文件索引，按字节偏移填 SQE，用 `user_data` 关联原操作 | 读取原操作 CQE 的 `res`。[取消请求](https://man7.org/linux/man-pages/man3/io_uring_prep_cancel.3.html)有独立结果，不能当作原操作完成。需处理短 I/O |
| [SPDK NVMe 驱动](https://spdk.io/doc/nvme.html) | 依据已选存储路径连接或复用控制器，核验命名空间身份和块大小。准备可用于该队列的 [DMA 缓冲](https://spdk.io/doc/memory.html)，以命名空间、队列对、缓冲地址、起始 LBA 和块数调用 [`spdk_nvme_ns_cmd_read` 或 `spdk_nvme_ns_cmd_write`](https://spdk.io/doc/nvme_8h.html) | 驱动队列进度并处理回调，检查实际完成状态。NVMe-oF 可达性不能单独证明 HBM 可作为 DMA 目标 |
| [SPDK bdev](https://spdk.io/doc/bdev_pg.html) | 打开或引用设备描述符，执行时使用所属线程的 I/O channel。按选用的字节或块接口检查对齐，按需换算 LBA | [原生提交](https://spdk.io/doc/group__bdev__io__submit__functions.html)成功后由回调写入后端完成队列。若已向 TE 受理，后续即使原生提交失败也要交付终态。释放原生 I/O 对象后仍须保留可供 `GetTransferStatus` 读取的结果 |
| [GDS / cuFile](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/cufile-api-functional-specification.html) | 本机注册文件句柄，按需登记设备缓冲，分别传入文件偏移和缓冲区偏移 | 关联每项完成记录，检查实际完成字节和设备同步条件。不能用批次取消请求代替单项终态，也按[直达条件](https://docs.nvidia.com/gpudirect-storage/o-direct-guide/index.html)排除经主机缓冲的兼容路径 |

共享文件和远端块设备可由能直接打开它们的节点执行。远端私有盘在持盘方注册，发起方不得将对端的 fd 当作本地句柄。若存储后端只能读到 DRAM，TE 在后续阶段衔接网络或设备传输。文件空间管理、业务版本发布和可选持久化均在传输契约之外。

</details>

#### UB 与 HIXL 共用的地址换算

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
/// @param[in] req Validated request with absolute addresses.
/// @param[in] source Registered local range.
/// @param[in] target Borrowed target descriptor.
/// @param[out] read True for READ, false for WRITE.
/// @param[out] localAddr Address in the initiating process.
/// @param[out] remoteAddr Published address in the remote process.
/// @return OK when the full ranges and direction are valid.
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

## 6. 约束与风险

### 6.1 约束

`Query`、`Submit`、`GetTransferStatus` 和取消均须允许并发调用。后端自行保护任务与设备上下文。每个实例独立接管和排空，不能依赖一个全局互斥锁串行调用来满足契约。只有 `Finalize` 可以阻塞至收尾结束。

### 6.2 性能与资源上限

**位于每一项传输的关键路径。** 登记与批次初始化可分摊，逐项能力判断、投递和完成读取会直接累积到端到端时延。

| 环节 | 主要影响 | 验证方法 |
| --- | --- | --- |
| `Query` | 重复查找登记、打开连接或加载运行库放大候选数量的成本 | 分离登记、首次建链和稳态。命中引用时不重新探测、建链或导入 |
| `Submit` | 合批减少投递次数，过大分组可能放大排队时延 | 逐项记录受理，分别观察原生投递数、拒绝率和批次尾时延 |
| 进度与回收 | 慢项占用结果槽，错误地延迟归还硬件额度会阻塞其他批次 | 验证原生资源可安全归还时及时复用，已完成记录可读到 `FreeBatch`，用户长期保留句柄不占用设备额度 |

### 6.3 风险与诊断

| DFX 故障点 | 处理原则 | 观察与恢复 |
| --- | --- | --- |
| 登记准备未结束 | `K_NOT_READY` 保留原记录，重入推进同一准备。撤销时走注销 | 核对准备次数与导出属性。公共登记预算和重试边界需与段管理实现一起验证 |
| 建链或投递失败 | 区分接管前拒绝与已接管错误。后端报告影响范围，只有执行器可以按[回退条件](TransferExecutor详细设计.md#建链失败后的自动回退)重选 | 记录实例、批次序号、原下标、阶段与底层原因。队列满直接返回，不隐式重排 |
| 查询出错、原生超时或完成丢失 | 无法证明停止访问时继续持有引用并隔离相关资源，禁止伪造终态 | 跟踪最久未决项和排空进度，按后端的停止访问条件恢复 |
| 排空或撤权失败 | 隔离未安全释放的实例和登记。不得销毁仍可能被回调访问的状态 | 区分 `Drain`、注销和 `Finalize` 失败，其他独立实例继续服务 |

## 7. 落地步骤

1. 在公共头文件实现基类、批次槽和只读访问器，以可控后端验证建批、受理、查询和排空。
2. 逐个接入四个内存后端，复用同一组契约测试。每次分别校验只装该后端和多后端并存。
3. 联调 SDK 和 Worker 的读写与故障恢复。存储适配沿用预留边界，单独验收。

## 8. 测试方案

### 8.1 单元测试（UT）

以可控后端记录调用序列。覆盖非连续下标、空输出、查询重入、准备失败、重复取消、最后一项与并发读取交错。断言未接管项无完成事件，每次成功建批恰有一次配对清理。

### 8.2 集成与系统测试（IT / ST）

| 用例 | 激励 | 断言 |
| --- | --- | --- |
| IT1 / UC1 | 登记、首次访问、重复访问，再注销 | 原生记录按描述复用，普通命中不重复导入，撤权后不能建立新访问 |
| IT2 / UC2 | 同一批出现拒绝及乱序完成 | 逐项状态关联原下标，未接管项无原生访问 |
| IT3 / UC3 | 两实例并发启动，在途期间关闭其中之一 | 初始化失败和停机只影响所属实例，退出顺序可验证 |

#### 后端契约

1. A 登记本机 `StorageAllocator` 管理的远端命名空间窗口，存储端不运行 TE。验证从该实例已写入的区间回读到可 DMA 的 DDR。分别验证 HBM 直达、中转和未提供中转区且无法直达的错误。只注册一个内存回环实现和一个文件实现，分别验证内存读写、同段不同文件同偏移、不同提供方使用相同成员号以及非零授权起点。
2. 同批三项分别返回 `K_OK`、`K_TRY_AGAIN` 和 `K_NOT_SUPPORTED`。首项可重复查询且只结算一次。第二项直接报告 `K_TRY_AGAIN`，不查询其他后端，也不进入后台重试队列。第三项按能力继续选择其他路径。重复查询和前一实例的迟到快照不得改变当前结果。
3. 验证完成乱序、短读、未知写入结果、取消后原操作成功、取消不受支持、单项超时与迟到完成。任何时候都不能提前注销仍被使用的资源。
4. 验证直达路径在覆盖全部区间时才可选中。宿主已提供可用内存时，文件到 DRAM 的后端可与设备拷贝后端组合，向应用返回一项结果。
5. 验证启动失败、设备移除和查询故障。让两个后端各保留一个在途操作，确认两者均收到 `Drain()` 且宿主无需等待。令 `GetTransferStatus` 成功返回空结果，验证 TE 未提前注销。收齐终态、调用 `FreeBatch` 并完成注销后，阻塞其中一个后端的 `Transport::Finalize()`，确认另一后端可独立退出。分别注入排空启动失败、注销未完成、后端退出报错和驱动卡住，核对故障报告、资源保活及无重复清理。
6. 对同一组内存或文件描述改变偏移和长度，验证后端在 `Query` 中检查完整范围及内部尾片。模拟 64 MiB 的内存写入，单条设备命令上限为 16 MiB。后端可内部拆分时，验证执行器只提交一个操作且只收到一条完成记录。后端无法处理尾片时，确认 `Query` 返回 `K_NOT_SUPPORTED`，执行器可改选能处理完整区间的后端。两个步骤无法共用同一块缓冲时，禁止直接串联。
7. 慢注册期间其他请求仍能收取终态。同一后端记录的重复注册保持幂等，放弃时可撤销。两个缓冲共享物理登记时可独立注销。资源注册成功后改变连接代次，验证旧连接不执行新访问。
8. 纯内存后端沿用文件接口默认实现。文件后端用一块 HBM 交替访问两个文件，验证一个文件注销或注册失败不影响其他记录。
9. 验证空批次整体拒绝、整批逐项拒绝、部分受理和查询失败。复用输出容器时不遗留上次的结果，逐项受理错误和完成错误均保留原因。
10. 固定调用方、TE 调度代码、文件读取和设备拷贝后端。在 A 实例验证经 DRAM 中转，在 B 实例初始化时额外选择直读后端。对两个实例提交相同的对齐和未对齐读取。核对 B 在路径不适用时按策略回退或拒绝。另令 B 的直读后端启动失败，确认 B 初始化失败，已就绪的 A 仍能使用原路径。
11. 同一批并发首次选中同一实例，只调用一次 `AllocateBatch`。注入初始化失败，验证无 Submit 或 FreeBatch，其他实例继续执行。成功后全拒绝仍须调用一次 FreeBatch。
12. 提交稀疏下标，复核 `GetRequest` 返回的引用、登记版本和 `GetDeadline` 的截止点。模拟旧路径失败后的追加提交，验证不重新建批、不重置预算、不复用已封口投递组。
13. 模拟终态已经被读取时仍有一个并发查询或取消尚未退出。检查 TE 延后调用 `FreeBatch` 且只调用一次。保留用户句柄、提前销毁句柄、无人等待三种场景均不得延长后端资源占用。

### 8.3 性能与恢复验证

在同一负载下分别记录冷启动、首次访问和稳态结果。按后端核对投递数、在途额与完成数，再看端到端平均时延、P99、P99.99 和 PMax。故障后重复访问验证旧凭据、旧连接或迟到回调不会干扰新请求。各后端的第 8 章给出协议专属断言。
