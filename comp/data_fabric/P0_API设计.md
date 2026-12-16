# DataFabric 公开接口设计（C++ / Python）

本文定义批量传输的调用方式、结果语义和 P0 验收范围。示例中的范围由内存或存储所有者授权。具体设备是否可用取决于加载的后端和当前执行环境。

## 1. 调用模型

应用直接创建 `TransferEngine te;`，Python 使用 `te = TransferEngine()`。通过同一实例接入内存、管理段、提交和等待传输。`te.Available()` 表示引擎已就绪且有运行中的后端。具体请求是否可达取决于两端资源和传输方向。独立传输无需启动 MemoryEngine（ME）。跨节点分配和直接访问见 [MemoryEngine](memory_engine/README.md)。

| 操作 | C++ | Python | 返回含义 |
| --- | --- | --- | --- |
| 同步提交 | `TransferSync(requests, timeoutUs)` | `transfer_sync(requests, timeoutUs)` | 等待完成并返回逐项结果 |
| 异步提交 | `TransferAsync(requests, handle)` | `transfer_async(requests)` | 返回受理结果，成功时取得句柄 |
| 查询或等待 | `Wait(handle, timeoutUs)` | `wait(handle, timeoutUs)` | 返回当前批次快照或最终结果 |
| 取消一项 | `CancelTransfer(handle, taskId)` | `cancel_transfer(handle, taskId)` | 请求停止指定下标的任务，后续仍须检查状态 |

### 1.1 请求与寻址

`local` 是本次传输在本地 DRAM 或 HBM 上的起始地址，可位于当前 TE 已登记范围内的任意合法偏移。`READ` 从指定位置读入 `local`，`WRITE` 将 `local` 的内容写到指定位置。`length` 是两端要传输的字节数，必须大于零。

| 目标段 | C++ 聚合初始化顺序 | `targetOffset` 的含义 |
| --- | --- | --- |
| `MemorySegment` | `opcode, local, targetId, targetOffset, length`，可追加 `timeoutUs` | 目标地址域中发布的内存地址，可直接使用成员基址加字节偏移 |
| `FileSegment` | `opcode, local, targetId, targetOffset, length, timeoutUs, fileId` | 指定文件或块设备成员内的字节偏移 |

前五个字段对两种请求相同。`timeoutUs` 默认为 0，`fileId` 位于末尾且默认留空。文件请求可在初始化后单独赋值 `req.fileId`。`targetId` 是当前 TE 实例打开或持有的段句柄。文件请求必须指定 `FileID`，内存请求省略该字段。每个请求落在一份有效授权内。一次提交可混合不同方向和介质。跨成员或跨授权的搬运由调用者构造多项请求，保存业务分片与下标的对应关系。

### 1.2 调用前准备

- **本地内存。** 外部裸地址通过 `te.RegisterLocalMemory(addr, size, buffer)` 登记。需要新的本地传输内存时调用 `te.Allocate(size, options, buffer)`。两者均返回可在本实例提交的 `Buffer`。
- **已有 Buffer。** 使用 ME 或另一 TE 交付的 `Buffer` 时，先调用 `te.RegisterBuffer(buffer)`，沿用原分配的归属和占用记录。该内存在执行地址域中必须可访问。以 `Data()` 和 `Size()` 确定可用范围，禁止用裸地址重新登记来绕开原分配的生命周期。
- **发布段。** `OpenSegment` 打开提供方的默认段或命名段。`GetSegmentInfo` 给出授权可见的成员。内存成员的发布地址用于寻址，不能在访问方直接解引用。文件成员的 `FileID` 由提供方分配。
- **存储分配。** DataSystem 选定节点和成员。持有管理权的提供方经 `FileSegment::Allocate` 取得 `StorageExtent`。远端访问方只需获得位置和相应授权。打开远端段不授予分配权。

调用者在提交前确认业务位置仍有效，并与所有者共同保持两端分配和访问授权有效，直到本次访问结束。构造请求不会延长分配寿命。TE 只按已登记的范围和当前授权执行传输，不能从复用后的数字地址识别调用方原本期望的分配。

## 2. 调用示例

### 2.1 同步读取发布的内存

以下 C++ 示例使用第 5 章的声明，省略初始化和命名空间。`address` 是来源段中已授权的目标地址，`dst` 能容纳 `bytes` 字节。`callStatus` 表示调用状态，数据是否交付看对应项。

```cpp
TransferResult ReadIntoBuffer(TransferEngine &te, SegmentID segment,
                              uint64_t address, size_t bytes, const Buffer &dst)
{
    Request req{Request::OpCode::READ, dst.Data(), segment, address, bytes};
    return te.TransferSync({req});
}
```

若调用成功且 `tasks[0].state == TransferState::kCompleted`，指定字节已按约定可见。业务校验和后续算子同步由调用方完成。

### 2.2 异步提交混合批次

下面的批次从内存读取一页，从 SSD 读取一页，再把第三页写到 SSD 的另一处。三个本地页不重叠，长度均为 `n`。调用方已检查 `0 < n <= hbm.Size() / 3`、各项授权和源数据就绪条件。`readOffset`、`writeOffset` 均从各自文件成员的起点计算。

```cpp
Status StartBatch(TransferEngine &te, const Buffer &hbm, size_t n,
                  SegmentID mem, uint64_t address, SegmentID files,
                  FileID src, uint64_t readOffset, FileID dst,
                  uint64_t writeOffset, TransferHandle &handle)
{
    using Op = Request::OpCode;
    auto *base = static_cast<std::byte *>(hbm.Data());
    constexpr uint64_t timeoutUs = 5000;
    std::vector<Request> requests{
        {Op::READ,  base,         mem,   address,     n},
        {Op::READ,  base + n,     files, readOffset,  n, timeoutUs, src},
        {Op::WRITE, base + 2 * n, files, writeOffset, n, timeoutUs, dst}
    };
    return te.TransferAsync(requests, handle);
}
```

两项文件操作各有 5000 微秒预算，第一项未设单项时限。`StartBatch` 返回成功后，请求数组可以销毁。调用者继续持有目标页、源页和存储位置。下例在业务放弃第 2 项时请求取消，然后等待所有项结束。

```cpp
TransferResult FinishBatch(TransferEngine &te, const TransferHandle &handle,
                           bool abandonCold)
{
    auto snapshot = te.Wait(handle, 0);
    if (snapshot.callStatus.IsOk() && abandonCold &&
        snapshot.tasks.at(1).state == TransferState::kPending) {
        auto cancel = te.CancelTransfer(handle, 1);
        (void)cancel;  // 即使取消不受支持，也须等待访问结束。
    }
    return te.Wait(handle, -1);
}
```

前两项成功后才能把两页作为完整输入交给算子。第三项成功保证约定字节已写入且对后续约定读取可见。持久化是独立可选能力，普通写成功不承诺掉电可恢复。DataSystem 根据业务版本、校验结果及所需的可靠性条件决定何时发布。

### 2.3 Python

Python 直接创建 `TransferEngine()`，通过该实例登记缓冲、打开段并调用下列函数。Python 使用相同的方向、下标和结果语义。可选字段 `timeoutUs` 和 `fileId` 使用关键字传入。两个示例分别读取内存和文件。

```python
def read_sync(te, dst, segment, address, length):
    req = Request(RequestOpcode.READ, dst.data(), segment, address, length)
    return te.transfer_sync([req])


def read_async(te, dst, segment, file_id, offset, length):
    req = Request(RequestOpcode.READ, dst.data(), segment, offset, length,
                  timeoutUs=5000, fileId=file_id)
    handle = te.transfer_async([req])
    return te.wait(handle, -1)
```

控制操作失败时抛出 `TransferError`，从 `error.status` 获取状态。先检查 `result.callStatus.is_ok()`，再逐项检查 `result.tasks[i].state`。传入的地址为整数，调用者须保持实际内存及其所有者存活。若异步等待提早返回，调用者应保留句柄以便继续查询。

### 2.4 本机与远端 SSD 回读

同一调用形式可从本机文件、远端私有 SSD、共享文件或块设备读取。`offset` 已包含分配在成员内的起点，访问子区间时只叠加一次相对偏移。

```cpp
TransferResult LoadToHbm(TransferEngine &te, const Buffer &dst,
                         SegmentID segment, FileID fileId,
                         uint64_t offset, size_t length)
{
    Request req{Request::OpCode::READ, dst.Data(), segment, offset, length};
    req.fileId = fileId;
    return te.TransferSync({req});
}
```

### 2.5 提供方预留与写入

以下示例运行在持有分配权的一侧。调用者提供已就绪的源数据和空的输出对象，在提交前取得分配。`TransferAsync` 若拒绝整批，提供方可立即归还本次预留。若归还失败，调用者保留 `extent` 并处理该错误。

```cpp
Status StartWrite(TransferEngine &te, FileSegment &files, FileID fileId,
                  const Buffer &src, StorageExtent &extent, TransferHandle &handle)
{
    auto status = files.Allocate(fileId, src.Size(), extent);
    if (!status.IsOk()) {
        return status;
    }
    Request req{Request::OpCode::WRITE, src.Data(), files.Id(),
                extent.offset, src.Size(), 0, extent.fileId};
    auto submit = te.TransferAsync({req}, handle);
    if (!submit.IsOk()) {
        auto release = files.Free(extent);
        if (!release.IsOk()) {
            return release;
        }
    }
    return submit;
}
```

成功受理后，调用者保留源和分配，用 `Wait` 检查对应项。写入成功的区间可继续持有并发布。失败时，调用者确认旧访问均已结束且区间未发布后，再由提供方归还。远端写入仍由持有分配权的一侧预留，写入方只接收位置和访问授权，见[存储设计](storage/详细设计.md)第 3 章。

### 2.6 DataSystem 接入

一次批量获取可包含多个 key，每个 key 可能需要多片 HBM。适配器先选定版本和位置，按每个目标页构造请求，并保存 `请求下标 → key、分片、目标页`。TE 可以按路径合批，但只按原请求下标返回结果。缺片时，适配器只重选失败位置，保留已经安全交付的其他分片。整组需要完整性校验时，校验通过后再交付。

### 2.7 接入已有 Buffer

以下函数接入另一分配方已交付的 `Buffer`。调用方已在 `te` 上打开源段并核对授权。示例只读取一次，频繁传输时可以跨批次复用登记。`result` 为空表示登记失败，返回值是登记错误。非空时它保存传输结果，返回值是注销状态。两项结果分别检查。

```cpp
Status ReadIntoSharedBuffer(TransferEngine &te, const Buffer &dst,
                            SegmentID segment, uint64_t address,
                            std::optional<TransferResult> &result)
{
    result.reset();
    auto status = te.RegisterBuffer(dst);
    if (status.IsError()) {
        return status;
    }
    result = ReadIntoBuffer(te, segment, address, dst.Size(), dst);
    return te.UnregisterBuffer(dst);
}
```

本例约定调用前 `dst` 尚未接入当前 TE，源范围足以覆盖整个目标。`TransferSync` 返回时本次访问已结束，即使传输失败也应解除此次登记。若注销返回 `K_NOT_READY`，调用方保留 `dst` 并重试注销，不能重放传输。注销成功只解除当前 TE 的使用关系，原分配方仍需等待其他登记、直接访问视图及设备事件结束才能回收。

## 3. 结果、等待和回收

### 3.1 调用状态与逐项状态

| 字段 | 含义 |
| --- | --- |
| `callStatus` | 参数校验、引擎、提交或等待本身的状态。调用成功仍可包含失败项 |
| `tasks[i]` | 第 i 项的状态、已确认字节数及错误。受理后与原数组一一对应 |
| `overall` | 批次摘要。存在失败项时仍须检查其他项是否在途 |

空数组、无效的引擎或输出句柄引起整批拒绝。异步提交失败时不生成可用句柄，不保留该批的访问。同步提交在受理前失败时返回非成功的 `callStatus` 和空 `tasks`。已受理批次中，单项越界、过期、权限不足或路径不可用按项报告，其余独立请求可以继续。无顺序保证的目标重叠写在提交前拒绝。

| 状态 | 含义 | 该请求能否继续访问两端资源 |
| --- | --- | --- |
| `INITIAL` | 受理过程中的初始状态，查询不返回此状态的单项 | 尚未提交 |
| `PENDING` | 排队、执行中或正在确认访问结束 | 可能 |
| `INVALID` | 该项校验未通过，未发起访问 | 否 |
| `COMPLETED` | 所需字节已交付并满足可见性条件 | 否 |
| `CANCELED` | 取消已完成 | 否 |
| `TIMEOUT` | 请求的微秒预算已用尽且访问已结束 | 否 |
| `FAILED` | 执行失败且访问已结束 | 否 |

`overall.state` 依次按 `FAILED > TIMEOUT > CANCELED > INVALID > PENDING > COMPLETED` 取最高优先级状态，仅全部成功时为 `COMPLETED`。同级取下标最小项的错误。`overall.transferredBytes` 累加各项已确认字节数，同一字节的重试不重复累计。部分字节成功不能作为完整或连续可消费范围的证明。

**复用由所有者判断。** 终态表明该项已停止访问两端。传输完成不会触发 `Free`。本地传输内存由调用方显式申请和归还，业务数据的空间分配仍由所有者管理。调用方与提供方还须确认其他请求、视图和外部消费流已结束。空间管理方在仍有占用时对归还或注销返回 `K_NOT_READY`。

### 3.2 超时和取消

`Request::timeoutUs` 是单项传输的相对时限，单位为微秒，0 表示不单独限时。从引擎受理该批次时用本地单调时钟计时。排队、资源注册、传输、分片、中转和重试共用预算。跨进程只传递剩余时长，发起方继续执行原时限。Python 拒绝负的单项时限。语言绑定和后端转换时间单位时均须检查整数溢出。

单项时限先到时，TE 停止派发该项的新操作，并尝试取消已提交操作。访问尚未结束时仍为 `PENDING`，确认结束后报告 `TIMEOUT`。其他项独立推进。请求在时限前已经完成时保留实际结果。剩余预算已耗尽时不得传 0 重新发起一次不限时的操作。

`TransferSync` 和 `Wait` 的参数 `timeoutUs` 以微秒计，从进入本次调用开始计算。单项字段和调用参数作用域不同。例如 `req.timeoutUs = 5000`、`te.Wait(handle, 2000)` 分别表示该项有 5000 微秒传输预算，本次等待的时限为 2000 微秒。若届时仍有未完成项，按下表处理。等待或轮询不会重置单项预算。调用超时与单项超时各自报告，先触发的停止原因决定该项的停止流程。

| `timeoutUs` | `TransferSync` | `Wait` |
| --- | --- | --- |
| `-1` | 等待所有项到达终态 | 等待所有项到达终态 |
| `0` | 参数非法，返回 `K_INVALID` | 立即返回快照，不改变任务 |
| 正数 | 到期请求取消未完成项，等该批对两端的访问结束再返回 | 到期返回调用超时和可见快照，同时请求取消未完成项 |
| 小于 `-1` | 参数非法 | 参数非法 |

- 等待超时通过 `callStatus` 返回 `K_RPC_DEADLINE_EXCEEDED`。只发生单项超时且本次等待正常结束时，`callStatus` 成功，超时体现在 `tasks[i]`。
- 同步调用不交出句柄。超时后的排空时间可能超过指定等待时长。无法保证排空或隔离的路径必须使用安全中转，或在受理该项前拒绝。
- 异步等待超时后仍可使用同一句柄查询。取消操作按原下标执行，可重复请求。收到取消请求后，已经完成的项仍保持其结果。不能把取消受理、连接断开或设备报错单独当作访问结束证据。
- 句柄仅可移动。销毁句柄释放调用方的查询引用，引擎继续跟踪已受理的工作。等到所有项结束后再销毁句柄可保留完整结果。对同一句柄的 `Wait` 和 `CancelTransfer` 由调用方串行执行，不同批次可并发。

## 4. 范围和错误处理

| 条件 | 返回位置 | 调用方处理 |
| --- | --- | --- |
| 非法批次或句柄 | 控制操作的 `Status` 或 `callStatus` | 修正参数。查询失败时不能据此释放旧批次 |
| 长度为零、越界或 `FileID` 与段类型不匹配 | `tasks[i]` 为 `INVALID`，错误为 `K_INVALID` | 检查起点、长度和目标布局 |
| 已选位置过期或被撤销 | 逐项返回失效原因 | 宿主刷新同版本位置和权限，确认旧尝试结束后再提交 |
| 请求要求的路径不可用 | `tasks[i]` 为 `FAILED`，错误为 `K_NOT_SUPPORTED` | 调用方决定是否放宽条件或更换位置 |
| 访问仍在进行 | 注销、关闭或释放返回 `K_NOT_READY` | 等待占用解除，再重试回收 |
| 设备或网络错误 | 逐项返回后端错误，如 `K_RDMA_ERROR` | 先检查写入结果是否确定，再决定是否重试 |

TE 按内存和文件的访问能力、部署约束和可用路径选路。若部署禁止主机中转且没有满足条件的路径，显式失败。权限校验失败时停止该项，任何重试都必须重新满足原授权条件。

## 5. C++ 类型与签名

以下为 C++17 接口声明。控制操作使用 `datasystem::Status`，批次结果保留调用状态和逐项错误信息。必填对象以引用传递，输入对象使用 `const` 引用。`Request::local`、`Buffer::Data()` 和 `RegisterLocalMemory` 的 `addr` 表示实际内存地址，使用 `void *`。代码展示传输契约和接入所需的类型，省略引擎配置、构造实现及后端私有字段。第 2、7 章的片段使用同一命名空间。传输句柄和段句柄仅由所属 TE 实例解释，不能作为跨进程凭证。

```cpp
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <optional>
#include <vector>

namespace datasystem::transfer {
using Status = datasystem::Status;
using SegmentID = uint64_t;
enum class FileID : uint32_t {};

struct Request {
    enum class OpCode { READ, WRITE };
    OpCode opcode;
    void *local;
    SegmentID targetId;
    uint64_t targetOffset;
    size_t length;
    uint64_t timeoutUs = 0;
    std::optional<FileID> fileId = std::nullopt;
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

class Buffer {
public:
    Buffer();
    Buffer(Buffer &&) noexcept;
    Buffer &operator=(Buffer &&) noexcept;
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    void *Data() const;
    size_t Size() const;
private:
    friend class TransferEngine;
    friend class MemoryEngine;
    struct State;
    std::shared_ptr<State> state_;
};

struct BufferOptions {
    std::string location = "*";
    int32_t numaNode = -1;
};

struct FileOptions;  // 后端配置、权限、受管边界与分配约束

struct FileInfo {
    FileID fileId;
    bool readable, writable, allocatable, supportsPersistence;
    uint64_t capacity, alignment;
    std::optional<uint64_t> freeBytes, maxFreeExtent;
};

struct StorageExtent {
    FileID fileId;
    uint64_t offset, length, allocatedSize;
private:
    friend class FileSegment;
    uint64_t allocationId_, generation_;  // 由原分配方核验
};

class FileSegment {
public:
    SegmentID Id() const;
    Status RegisterFile(const FileOptions &options, FileID &out);
    Status GetFileInfo(FileID fileId, FileInfo &out) const;
    Status UnregisterFile(FileID fileId);
    Status Allocate(FileID fileId, uint64_t bytes, StorageExtent &out);
    Status Free(const StorageExtent &extent);
private:
    friend class TransferEngine;
    struct State;
    std::shared_ptr<State> state_;
};

struct SegmentInfo {
    enum class Kind { Memory, File };
    struct Member {
        uint64_t address;
        size_t length;
        std::string location;
    };
    Kind kind;
    std::vector<Member> buffers;
    std::vector<FileInfo> files;
};

class TransferEngine {
public:
    TransferEngine();
    ~TransferEngine();
    TransferEngine(const TransferEngine &) = delete;
    TransferEngine &operator=(const TransferEngine &) = delete;
    bool Available() const;

    Status Allocate(size_t size, const BufferOptions &options, Buffer &out);
    Status Free(Buffer &buffer);
    Status RegisterLocalMemory(void *addr, size_t size, Buffer &out);
    Status UnregisterLocalMemory(Buffer &buffer);
    Status RegisterBuffer(const Buffer &buffer);
    Status UnregisterBuffer(const Buffer &buffer);

    Status CreateFileSegment(const std::string &name, FileSegment &out);
    Status OpenSegment(SegmentID &out, const std::string &peer,
                       const std::string &name = {});
    Status GetSegmentInfo(SegmentID segment, SegmentInfo &out);
    Status CloseSegment(SegmentID segment);

    TransferResult TransferSync(const std::vector<Request> &requests,
                                int64_t timeoutUs = -1);
    Status TransferAsync(const std::vector<Request> &requests,
                         TransferHandle &handle);
    TransferResult Wait(const TransferHandle &handle, int64_t timeoutUs = -1);
    Status CancelTransfer(const TransferHandle &handle, size_t taskId);
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace datasystem::transfer
```

`Buffer` 和 `TransferHandle` 可移动、不可复制。`Request` 是可复制的传输描述，内存请求只需初始化前五个字段。`StorageExtent` 的副本共享同一分配身份，复制不会延长分配寿命或增加归还次数。空间管理方核验原分配记录，调用者修改字段不会扩大权限。

`CreateFileSegment` 取得提供方的本地管理入口，`Id()` 用于本地传输。发布范围由提供方显式授权。`OpenSegment` 返回当前 TE 的 `SegmentID`，只能用于打开时绑定的发布实例。`GetSegmentInfo` 按 `kind` 返回当前可见的内存成员或文件成员，成员能力仍受本次授权约束。`CloseSegment` 只关闭当前 TE 的访问引用，提供方的原分配和独立的直接访问视图仍然有效。`FileInfo.allocatable` 表示该成员可受管，不能用作分配凭证。`FileOptions` 的配置边界与持久化扩展见[存储设计](storage/详细设计.md)。

`Buffer` 的公共定义可独立包含。两个引擎都能访问其内部记录，公开头文件无需包含另一引擎的定义。接入与结束操作按来源配对，详见 [Buffer 的归属与注销](buffer/详细设计.md)。

| 接入 | 结束 | 成功后的效果 |
| --- | --- | --- |
| `te.Allocate` | `te.Free` | 归还本实例分配的本地内存，原句柄失效 |
| `te.RegisterLocalMemory` | `te.UnregisterLocalMemory` | 解除外部地址登记，原登记句柄失效，外部所有者释放实际内存 |
| `te.RegisterBuffer` | `te.UnregisterBuffer` | 只移除当前实例对外来缓冲的登记，原句柄仍归原分配方 |

## 6. Python 签名

以下使用类型声明表示 Python 绑定。省略状态对象及各设备后端的实现。方向与 C++ 枚举一一对应，状态、结果与寻址字段同名。Python 的 `TransferHandle` 由 `transfer_async` 返回。

```python
from __future__ import annotations
from dataclasses import dataclass, field
from enum import Enum
from typing import Optional, Sequence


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


@dataclass(frozen=True)
class Request:
    opcode: RequestOpcode
    local: int
    targetId: int
    targetOffset: int
    length: int
    timeoutUs: int = field(default=0, kw_only=True)
    fileId: Optional[int] = field(default=None, kw_only=True)


class FileInfo:
    fileId: int
    readable: bool
    writable: bool
    allocatable: bool
    supportsPersistence: bool
    capacity: int
    alignment: int
    freeBytes: Optional[int]
    maxFreeExtent: Optional[int]


class StorageExtent:
    fileId: int
    offset: int
    length: int
    allocatedSize: int


class FileSegment:
    def id(self) -> int: ...
    def register_file(self, options: FileOptions) -> int: ...
    def get_file_info(self, fileId: int) -> FileInfo: ...
    def unregister_file(self, fileId: int) -> None: ...
    def allocate(self, fileId: int, size: int) -> StorageExtent: ...
    def free(self, extent: StorageExtent) -> None: ...


class TransferEngine:
    def available(self) -> bool: ...
    def transfer_sync(self, requests: Sequence[Request],
                      timeoutUs: int = -1) -> TransferResult: ...
    def transfer_async(self, requests: Sequence[Request]) -> TransferHandle: ...
    def wait(self, handle: TransferHandle,
             timeoutUs: int = -1) -> TransferResult: ...
    def cancel_transfer(self, handle: TransferHandle, taskId: int) -> None: ...
    def allocate(self, size: int, options: BufferOptions) -> Buffer: ...
    def free(self, buffer: Buffer) -> None: ...
    def register_local_memory(self, addr: int, size: int) -> Buffer: ...
    def unregister_local_memory(self, buffer: Buffer) -> None: ...
    def register_buffer(self, buffer: Buffer) -> None: ...
    def unregister_buffer(self, buffer: Buffer) -> None: ...
    def create_file_segment(self, name: str) -> FileSegment: ...
    def open_segment(self, peer: str, name: str = "") -> int: ...
    def get_segment_info(self, segment: int) -> SegmentInfo: ...
    def close_segment(self, segment: int) -> None: ...
```

## 7. 控制通道与所有权

TE 实例管理自身的地址索引、段句柄、后端和在途操作。`SegmentID` 与 `TransferHandle` 只对产生它们的实例有效，跨实例或旧代次的句柄应被拒绝。段句柄须能区分实例和代次，不能仅用各实例从零开始的槽位号。

退出时先停止新提交，排空已受理操作并撤销对外发布。按来源注销缓冲、归还本地分配，关闭段和连接，再销毁 TE。无法证明访问结束时保留相应引用并隔离资源。ME 独立管理自身的分配和视图。任一引擎退出都不能代替其他使用者归还占用，所有者需存活到其分配完成回收。

### 7.1 独立部署

提供方通过内置控制通道发布获准访问的成员。访问方按控制地址和段名打开段并查询 `SegmentInfo`，持有段引用直到所有访问结束。读取内存成员时，调用方先检查 `offset <= member.length`、`bytes <= member.length - offset` 和地址加法不会溢出，再使用已发布的地址。

```cpp
TransferResult ReadMember(TransferEngine &te, SegmentID segment,
                          const SegmentInfo::Member &member,
                          size_t offset, size_t bytes, const Buffer &dst)
{
    Request req{Request::OpCode::READ, dst.Data(), segment,
                member.address + offset, bytes};
    return te.TransferSync({req});
}
```

### 7.2 嵌入 Worker

DataSystem 注入 `SegmentDescProvider`，通过已有的认证通道交换段身份、成员和授权。对象键、版本和 RPC 消息由 Worker 管理。源位置变更后，由 DataSystem 先取得新位置和授权，再构造新请求。

远端分配由 DataSystem 协调，持盘方选定成员并调用 `Allocate`。访问者通过 `OpenSegment` 获得段句柄后，按获准的 `FileID` 和位置提交。持盘方控制分配生命周期，后端自行管理本地文件句柄、设备上下文和队列。

## 8. 接入和验收范围

| 阶段 | 验收要求 |
| --- | --- |
| P0 | 主机内存回环。覆盖独立运行和宿主注入控制通道、范围检查、句柄移动和销毁、逐项结果、取消与排空。验证两个 TE 的句柄隔离、外来 `Buffer` 的接入与注销。通过模拟 FileSegment 验证同偏移不同成员、成员缺失、权限与不支持路径的错误 |
| P1 | 接入 Ascend/HIXL，验证目标地址、设备上下文、注册复用和失败后的安全回收 |
| P2 | 接入 UCX/RDMA，沿用相同请求与结果语义。TCP、UB 现网路径在 P0～P2 内保持不变 |
| 存储和直接访存专项 | 在目标环境分别验证文件、跨 Worker 回读、设备直达与 ME 视图。P0 回环通过不能作为硬件能力证明 |

兼容入口 `datasystem::TransferEngine` 与 `datasystem::transfer` 的新接口分开编译。既有注册、单条读取与批量读取由适配器映射到相同的范围校验和传输实现。公开头文件不依赖 DataSystem Worker、RPC 框架或厂商 SDK。C++ 支持独立和嵌入两种控制通道，Python 首期使用独立模式。

进一步阅读[传输执行](transfer_engine/详细设计.md)、[Transport 接口契约](transfer_engine/Transport接口契约.md)、[内存登记](buffer/详细设计.md)、[内存发布](segment/详细设计.md)和[存储接入](storage/详细设计.md)。
