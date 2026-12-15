# DataFabric 公开接口设计（C++ / Python）

本文定义批量传输的调用方式、结果语义和 P0 验收范围。示例中的范围由内存或存储所有者授权。具体设备是否可用取决于加载的后端和当前执行环境。

## 1. 调用模型

应用通过 `DataFabric` 接入本地内存、打开内存段或取得存储区间。`fabric.Transfer()` 返回同一运行时的 TransferEngine。TE 提供两个提交入口，读写方向由每一项 `Request` 指定。

| 操作 | C++ | Python | 返回含义 |
| --- | --- | --- | --- |
| 同步提交 | `TransferSync(requests, timeoutMs)` | `transfer_sync(requests, timeoutMs)` | 等待完成并返回逐项结果 |
| 异步提交 | `TransferAsync(requests, &handle)` | `transfer_async(requests)` | 返回受理结果，成功时取得句柄 |
| 查询或等待 | `Wait(handle, timeoutMs)` | `wait(handle, timeoutMs)` | 返回当前批次快照或最终结果 |
| 取消一项 | `CancelTransfer(handle, taskId)` | `cancel_transfer(handle, taskId)` | 请求停止指定下标的任务，后续仍须检查状态 |

### 1.1 请求的两个端点

`local` 始终指调用进程已登记的 DRAM 或 HBM 切片。`range` 是已选定、已授权的内存或存储切片，可以位于本机或远端。两端长度相等且大于零。每个请求只有一个方向。

| `opcode` | `range` 的类型 | 数据流 |
| --- | --- | --- |
| `kRead` | `MemoryRange` | 指定内存 → 本地内存 |
| `kRead` | `StorageRange` | 指定存储区间 → 本地内存 |
| `kWrite` | `MemoryRange` | 本地内存 → 指定内存 |
| `kWrite` | `StorageRange` | 本地内存 → 指定存储区间 |

一次提交可包含不同介质和方向。普通搬运不接受两端都是存储或两端都要求第三方执行的组合。一个逻辑对象可由多项组成，由宿主保留其分片与请求下标的对应关系。

### 1.2 构造范围

- **本地内存**。对应用已有的地址调用 `RegisterLocalMemory`，或用 `DataFabric::Allocate` 取得已登记的 `Buffer`。`Slice(offset, length)` 产生轻量切片。切片随原内存失效，不能单独释放。
- **已发布内存**。`OpenSegment` 打开指定提供者的默认段或命名段。`GetSegmentInfo` 给出可见成员。以段句柄、成员标识、成员代次和相对偏移定位一个范围。打开段的权限和读取其中某个成员的权限分别检查。
- **存储**。持有分配权的一方从 `StorageResource` 取得 `StorageExtent`。远端使用者通过控制通道取得受限的区间引用。两者都可在授权范围内切片。存储后端负责将引用绑定到文件、持盘服务或块空间。

三个切片类型均为请求参数值。`offset` 从当前可用范围的起点算起。若边界为 `N`，应先检查 `offset <= N`，再检查 `length <= N - offset`，同时验证转换到实际地址时不会溢出。构造切片不延长授权，受理前仍需检查并固定原范围。

## 2. 调用示例

### 2.1 同步读取发布的内存

以下 C++ 示例使用第 5 章的声明，省略初始化和命名空间。调用方持有已登记的目标 `dst` 以及有读权限的 `src`，直到调用返回。`callStatus` 表示调用本身能否给出结果，数据是否交付看对应项。

```cpp
TransferResult ReadIntoBuffer(DataFabric &fabric, const MemoryRange &src,
                              const Buffer &dst)
{
    Request request{Request::OpCode::kRead, dst.Slice(0, src.length), src};
    return fabric.Transfer().TransferSync({request});
}
```

若调用状态正常且 `tasks[0].state == TransferState::kCompleted`，目标切片内的数据已按约定可见。业务校验和后续算子同步由调用方完成。

### 2.2 异步提交混合批次

下面的 `hot` 是内存范围，`cold` 可以来自本机或远端 SSD，`reserved` 是私有写入区间。三项分别访问 HBM 的三个不重叠切片，每项长度为 `n`。第三片在提交前已写好且满足可见性要求。调用方提前检查 `n > 0`、`n <= hbm.Size() / 3` 和各范围长度。

```cpp
Status StartBatch(TransferEngine &te, const Buffer &hbm, size_t n,
                  MemoryRange hot, StorageRange cold, StorageRange reserved,
                  TransferHandle &handle)
{
    using Op = Request::OpCode;
    std::vector<Request> requests{
        {Op::kRead,  hbm.Slice(0, n),     hot},
        {Op::kRead,  hbm.Slice(n, n),     cold},
        {Op::kWrite, hbm.Slice(2 * n, n), reserved}
    };
    return te.TransferAsync(requests, &handle);
}
```

`StartBatch` 返回成功后，请求数组可以销毁。外部缓冲及其所有者仍需保活。调用方可先轮询，再按业务时限决定是否取消某一项。以下代码只演示当业务已放弃第 2 项时如何停止它。

```cpp
TransferResult FinishBatch(TransferEngine &te, const TransferHandle &handle,
                           bool abandonCold)
{
    auto snapshot = te.Wait(handle, 0);
    if (snapshot.callStatus.IsOk() && abandonCold &&
        snapshot.tasks.at(1).state == TransferState::kPending) {
        auto cancel = te.CancelTransfer(handle, 1);
        // 即使后端不支持取消，也要继续等待。生产代码应记录取消结果。
        (void)cancel;
    }
    return te.Wait(handle, -1);
}
```

`tasks[0]`、`tasks[1]`、`tasks[2]` 分别对应内存读、存储读和存储写。前两项成功后才可把两片作为一个完整输入交给算子。写入完成只证明数据到达约定目标，DataSystem 另行检查版本、校验和持久化条件后发布。

### 2.3 Python

Python 绑定沿用同一方向、下标和状态语义。`dst` 已注册，`source` 是有界内存或存储切片。两段示例为独立调用。

```python
def read_sync(te, dst, source):
    req = Request(RequestOpcode.READ, dst.slice(0, source.length), source)
    return te.transfer_sync([req])


def read_async(te, dst, source):
    req = Request(RequestOpcode.READ, dst.slice(0, source.length), source)
    handle = te.transfer_async([req])
    return te.wait(handle, -1)
```

控制操作失败时抛出 `TransferError`，从 `error.status` 获取状态。`transfer_sync` 和 `wait` 返回 `TransferResult`。先检查 `result.callStatus.is_ok()`，再逐项检查 `result.tasks[i].state`。异步期间绑定层保留它接收的 Python 缓冲对象。用裸地址注册时，调用方负责保持实际分配存活。

### 2.4 本机与远端 SSD 回读

调用方先从选定的 `StorageExtent` 取得授权切片。下面的 `src` 既可以来自本地文件，也可以由远端持盘服务或共享存储授权。两种来源使用相同的调用形式，后端按位置选择实际执行路径。

```cpp
TransferResult LoadToHbm(TransferEngine &te, const StorageRange &src,
                         const Buffer &hbm, size_t pageOffset)
{
    Request req{Request::OpCode::kRead,
                hbm.Slice(pageOffset, src.length), src};
    return te.TransferSync({req});
}
```

写回时将方向设为 `kWrite`，`local` 指向数据已就绪的本地切片，`range` 必须来自允许写入的私有预留区间。位置与权限的取得过程见[存储空间与区间](storage/详细设计.md)。

### 2.5 DataSystem 接入

一次批量获取可包含多个 key，每个 key 可能需要多片 HBM。适配器先选定版本和位置，按每个目标页构造请求，并保存 `请求下标 → key、分片、目标页`。TE 可以按路径合批，但只按原请求下标返回结果。缺片时，适配器只重选失败位置，保留已经安全交付的其他分片。整组需要完整性校验时，校验通过后再交付。

## 3. 结果、等待和回收

### 3.1 调用状态与逐项状态

| 字段 | 含义 |
| --- | --- |
| `callStatus` | 参数校验、运行时、提交或等待本身的状态。调用成功仍可包含失败项 |
| `tasks[i]` | 第 i 项的状态、已确认字节数及错误。受理后与原数组一一对应 |
| `overall` | 批次摘要。存在失败项时仍须检查其他项是否在途 |

空数组、无效的引擎或输出句柄引起整批拒绝。异步提交失败时不生成可用句柄，不保留该批的访问。同步提交在受理前失败时返回非成功的 `callStatus` 和空 `tasks`。已受理批次中，单项越界、过期、权限不足或路径不可用按项报告，其余独立请求可以继续。无顺序保证的目标重叠写在提交前拒绝。

| 状态 | 含义 | 该请求能否再访问调用方内存 |
| --- | --- | --- |
| `INITIAL` | 受理过程中的初始状态，查询不返回此状态的单项 | 尚未提交 |
| `PENDING` | 排队、执行中或正在确认访问结束 | 可能 |
| `INVALID` | 该项校验未通过，未发起访问 | 否 |
| `COMPLETED` | 所需字节已交付并满足可见性条件 | 否 |
| `CANCELED` | 取消已完成 | 否 |
| `TIMEOUT` | 请求截止时间已到且访问已结束 | 否 |
| `FAILED` | 执行失败且访问已结束 | 否 |

`overall.state` 依次按 `FAILED > TIMEOUT > CANCELED > INVALID > PENDING > COMPLETED` 取最高优先级状态，仅全部成功时为 `COMPLETED`。同级取下标最小项的错误。`overall.transferredBytes` 累加各项已确认字节数，同一字节的重试不重复累计。部分字节成功不能作为完整或连续可消费范围的证明。

**复用条件按范围判断。** 某项终态仅证明该项对调用方内存的访问已结束。若其他请求、视图或外部消费流仍在访问同一范围，仍须等待。注销、释放和关闭操作遇到未结束的占用时返回 `K_NOT_READY`。

### 3.2 超时和取消

| `timeoutMs` | `TransferSync` | `Wait` |
| --- | --- | --- |
| `-1` | 等待所有项到达终态 | 等待所有项到达终态 |
| `0` | 参数非法，返回 `K_INVALID` | 立即返回快照，不改变任务 |
| 正数 | 到期请求取消未完成项，等调用方内存排空再返回 | 到期返回调用超时和可见快照，同时请求取消未完成项 |
| 小于 `-1` | 参数非法 | 参数非法 |

- 等待超时通过 `callStatus` 返回 `K_RPC_DEADLINE_EXCEEDED`。单项的 `deadlineNs` 为提交进程单调时钟上的绝对截止时间，零表示无限制。跨节点传递剩余预算。
- 同步调用不交出句柄。超时后的排空时间可能超过指定等待时长。无法保证排空或隔离的路径必须使用安全中转，或在受理该项前拒绝。
- 异步等待超时后仍可使用同一句柄查询。取消操作按原下标执行，可重复请求。收到取消请求后，已经完成的项仍保持其结果。不能把取消受理、连接断开或设备报错单独当作访问结束证据。
- 句柄仅可移动。销毁句柄释放调用方的查询引用，引擎继续跟踪已受理的工作。等到所有项结束后再销毁句柄可保留完整结果。对同一句柄的 `Wait` 和 `CancelTransfer` 由调用方串行执行，不同批次可并发。

## 4. 范围和错误处理

| 条件 | 返回位置 | 调用方处理 |
| --- | --- | --- |
| 非法批次或句柄 | 控制操作的 `Status` 或 `callStatus` | 修正参数。查询失败时不能据此释放旧批次 |
| 单项长度不匹配、越界 | `tasks[i]` 为 `INVALID`，错误为 `K_INVALID` | 检查起点、长度和目标布局 |
| 已选位置过期或被撤销 | 逐项返回失效原因 | 宿主刷新同版本位置和权限，确认旧尝试结束后再提交 |
| 请求要求的路径不可用 | `tasks[i]` 为 `FAILED`，错误为 `K_NOT_SUPPORTED` | 调用方决定是否放宽条件或更换位置 |
| 访问仍在进行 | 注销、关闭或释放返回 `K_NOT_READY` | 等待占用解除，再重试回收 |
| 设备或网络错误 | 逐项返回后端错误，如 `K_RDMA_ERROR` | 先检查写入结果是否确定，再决定是否重试 |

`transportHint` 是选路偏好。禁止主机中转等硬约束必须独立校验，无法满足时显式失败。具体约束字段随存储后端设计评审。权限校验失败时停止该项，任何重试都必须重新满足原授权条件。

## 5. C++ 类型与签名

以下为 C++17 接口声明。`Status` 使用 `datasystem::Status`。代码展示传输契约和接入所需的类型，省略运行时配置、构造实现及后端私有字段。第 2、7 章的片段使用同一命名空间。范围中的本地标识由当前运行时解释，不能作为跨进程凭证。

```cpp
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace datasystem::transfer {
using Status = datasystem::Status;
using SegmentID = uint64_t;

enum class Priority : uint8_t { kHigh, kMedium, kLow };
enum class TransportType : int {
    kUnspec = 0, kRdma = 1, kShm = 3, kGds = 5,
    kTcp = 7, kAscendDirect = 8, kUb = 11, kHylink = 15
};

struct BufferView {
    uint64_t bufferId, generation;
    size_t offset, length;
};

struct MemoryRange {
    SegmentID segment;
    uint64_t bufferId, generation;
    size_t offset, length;
};

struct StorageRange {
    uint64_t accessId, generation;
    size_t offset, length;
};

struct Request {
    enum class OpCode { kRead, kWrite };
    OpCode opcode;
    BufferView local;
    std::variant<MemoryRange, StorageRange> range;
    Priority priority = Priority::kHigh;
    TransportType transportHint = TransportType::kUnspec;
    uint64_t deadlineNs = 0;
    std::string policyName{};
};

enum class TransferState {
    kInitial, kPending, kInvalid, kCanceled, kCompleted, kTimeout, kFailed
};

struct TransferTaskStatus {
    TransferState state = TransferState::kInitial;
    size_t transferredBytes = 0;
    Status error;
};

struct TransferResult {
    Status callStatus;
    TransferTaskStatus overall;
    std::vector<TransferTaskStatus> tasks;
};

class TransferHandle {
public:
    TransferHandle();
    ~TransferHandle();
    TransferHandle(TransferHandle &&) noexcept;
    TransferHandle &operator=(TransferHandle &&) noexcept;
    TransferHandle(const TransferHandle &) = delete;
    TransferHandle &operator=(const TransferHandle &) = delete;
private:
    friend class TransferEngine;
    struct State;
    std::shared_ptr<State> state_;
};

class TransferEngine {
public:
    bool Available() const;
    TransferResult TransferSync(const std::vector<Request> &requests,
                                int64_t timeoutMs = -1);
    Status TransferAsync(const std::vector<Request> &requests,
                         TransferHandle *handle);
    TransferResult Wait(const TransferHandle &handle, int64_t timeoutMs = -1);
    Status CancelTransfer(const TransferHandle &handle, size_t taskId);
private:
    friend class DataFabric;
    TransferEngine();
    TransferEngine(const TransferEngine &) = delete;
    TransferEngine &operator=(const TransferEngine &) = delete;
};

class Buffer {
public:
    Buffer();
    Buffer(Buffer &&) noexcept;
    Buffer &operator=(Buffer &&) noexcept;
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    void *Data() const;
    size_t Size() const;
    BufferView Slice(size_t offset, size_t length) const;
private:
    friend class DataFabric;
    struct State;
    std::shared_ptr<State> state_;
};

struct BufferOptions {
    std::string location = "*";
    int32_t numaNode = -1;
};

struct SegmentInfo {
    struct Member {
        uint64_t bufferId, generation;
        size_t length;
        std::string location;
    };
    std::vector<Member> buffers;
};

class DataFabric {
public:
    DataFabric();
    ~DataFabric();
    DataFabric(const DataFabric &) = delete;
    DataFabric &operator=(const DataFabric &) = delete;
    bool Available() const;
    TransferEngine &Transfer();
    Status Allocate(size_t size, const BufferOptions &options, Buffer *out);
    Status Free(Buffer *buffer);
    Status RegisterLocalMemory(void *addr, size_t size, Buffer *out);
    Status UnregisterLocalMemory(Buffer *buffer);
    Status OpenSegment(SegmentID *out, const std::string &peer,
                       const std::string &name = {});
    Status GetSegmentInfo(SegmentID segment, SegmentInfo *out);
    Status CloseSegment(SegmentID segment);
};
} // namespace datasystem::transfer
```

`Buffer` 和 `TransferHandle` 是可移动、不可复制的句柄。`Buffer` 按取得方式显式注销或归还。`BufferView`、`MemoryRange`、`StorageRange` 是值类型。引擎按当前运行时的登记记录校验字段，手工更改字段不会扩大权限。`SegmentID` 仅在打开时绑定的提供者实例和段代次内有效。`accessId` 指向本地已验证的区间授权。内存发布、存储导入和 ME 分配操作见各专题。插件 ABI 与调用方接口独立管理。

## 6. Python 签名

以下使用类型声明表示 Python 绑定。省略状态对象及各设备后端的实现。方向与 C++ 枚举一一对应，状态、结果和范围字段同名。Python 的 `TransferHandle` 由 `transfer_async` 返回。

```python
from __future__ import annotations
from dataclasses import dataclass
from enum import Enum
from typing import Sequence, Union


class Priority(Enum):
    HIGH = 0
    MEDIUM = 1
    LOW = 2


class TransportType(Enum):
    UNSPEC = 0
    RDMA = 1
    SHM = 3
    GDS = 5
    TCP = 7
    ASCEND_DIRECT = 8
    UB = 11
    HYLINK = 15


class RequestOpcode(Enum):
    READ = 0
    WRITE = 1


class TransferState(Enum):
    INITIAL = 0
    PENDING = 1
    INVALID = 2
    CANCELED = 3
    COMPLETED = 4
    TIMEOUT = 5
    FAILED = 6


@dataclass(frozen=True)
class TransferTaskStatus:
    state: TransferState
    transferredBytes: int
    error: Status


@dataclass(frozen=True)
class TransferResult:
    callStatus: Status
    overall: TransferTaskStatus
    tasks: Sequence[TransferTaskStatus]


class Buffer:
    def data(self) -> int: ...
    def size(self) -> int: ...
    def slice(self, offset: int, length: int) -> BufferView: ...


@dataclass(frozen=True)
class Request:
    opcode: RequestOpcode
    local: BufferView
    range: Union[MemoryRange, StorageRange]
    priority: Priority = Priority.HIGH
    transportHint: TransportType = TransportType.UNSPEC
    deadlineNs: int = 0
    policyName: str = ""


class TransferEngine:
    def available(self) -> bool: ...
    def transfer_sync(self, requests: Sequence[Request],
                      timeoutMs: int = -1) -> TransferResult: ...
    def transfer_async(self, requests: Sequence[Request]) -> TransferHandle: ...
    def wait(self, handle: TransferHandle,
             timeoutMs: int = -1) -> TransferResult: ...
    def cancel_transfer(self, handle: TransferHandle, taskId: int) -> None: ...


class DataFabric:
    def transfer(self) -> TransferEngine: ...
    def allocate(self, size: int, options: BufferOptions) -> Buffer: ...
    def free(self, buffer: Buffer) -> None: ...
    def register_local_memory(self, addr: int, size: int) -> Buffer: ...
    def unregister_local_memory(self, buffer: Buffer) -> None: ...
    def open_segment(self, peer: str, name: str = "") -> int: ...
    def get_segment_info(self, segment: int) -> SegmentInfo: ...
    def close_segment(self, segment: int) -> None: ...
```

## 7. 控制通道与所有权

`DataFabric` 持有引擎、内存登记表和导入的访问引用。关闭运行时应先停止受理，再确认传输、借用和后端访问结束，最后释放登记与连接。运行时必须覆盖所属句柄的使用期。带有旧实例或旧代次的句柄一律拒绝。

### 7.1 独立部署

提供方在内置控制通道监听，显式发布允许访问的内存范围。访问方通过控制地址和可选的段名打开内存段。读取多个成员时先取得 `SegmentInfo`，按稳定的 `bufferId` 选择成员，持有段引用直到所有访问结束。

```cpp
TransferResult ReadMember(TransferEngine &te, SegmentID segment,
                          const SegmentInfo::Member &member,
                          size_t offset, size_t bytes, const Buffer &dst)
{
    MemoryRange range{segment, member.bufferId, member.generation, offset, bytes};
    Request req{Request::OpCode::kRead, dst.Slice(0, bytes), range};
    return te.TransferSync({req});
}
```

### 7.2 嵌入 Worker

DataSystem 适配器注入 `SegmentDescProvider`。在已验证的调用者上下文中，提供方按指定段名导出授权描述，使用方经 Worker RPC 取回描述并交给 DataFabric 校验。请求中只携带本地句柄和有界范围，Worker 对象键、访问凭据和 RPC 消息不进入传输接口。

存储访问按同样的权限原则接入。调用方通过本地资源或宿主控制通道取得区间引用，再生成 `StorageRange`。提供方校验资源、分配代次、权限与范围，并负责保持底层区间有效。设备或文件的打开参数留在提供方及其后端内。

## 8. 接入和验收范围

| 阶段 | 验收要求 |
| --- | --- |
| P0 | 主机内存回环。覆盖独立运行和宿主注入控制通道、范围检查、句柄移动和销毁、逐项结果、取消与排空。通过模拟存储引用验证请求表达和不支持路径的错误 |
| P1 | 接入 Ascend/HIXL，验证目标地址、设备上下文、注册复用和失败后的安全回收 |
| P2 | 接入 UCX/RDMA，沿用相同请求与结果语义。TCP、UB 现网路径在 P0～P2 内保持不变 |
| 存储和直接访存专项 | 在目标环境分别验证文件、跨 Worker 回读、设备直达与 ME 视图。P0 回环通过不能作为硬件能力证明 |

兼容入口 `datasystem::TransferEngine` 与 `datasystem::transfer` 的新接口分开编译。既有注册、单条读取与批量读取由适配器映射到相同的范围校验和传输实现。公开头文件不依赖 DataSystem Worker、RPC 框架或厂商 SDK。C++ 支持独立和嵌入两种控制通道，Python 首期使用独立模式。

进一步阅读[传输执行](transfer_engine/详细设计.md)、[内存登记](buffer/详细设计.md)、[内存发布](segment/详细设计.md)和[存储接入](storage/详细设计.md)。
