# DataFabric P0 对外 API（C++ / Python）

> 状态：P0 冻结稿。P0 只冻结公开接口和行为语义，不实现 HIXL、UCX/RDMA 数据面。
>
> 本文件冻结 `DataFabric` 顶层入口，以及其下的 `TransferEngine`、`MemoryManager` 子 API。`DataFabric` 是唯一的 composition root；TE 不再负责创建 MemoryManager。
>
> 参考实现：`~/workspace/Mooncake/mooncake-transfer-engine/tent`。本设计对齐 TENT 的 Segment、Request、异步提交和状态查询模型；公开层不暴露 Batch，内部可以用 batch/子批次实现调度，但不作为用户语义。不采用经典 TE 的 `installTransport` + 同步读写模型。
>
> 阶段范围：P1 接 Ascend/HIXL，P2 接 UCX/RDMA；TCP、UB 不在本轮范围。GVA/直访的 `MemoryEngine` 暂不实现，但作为同一个 `DataFabric` 下的后续 facade 预留。

## 1. 外部用户看到什么

业务模块通过 `DataFabric` 使用传输和内存能力，只描述“把哪段数据搬到哪里”，不描述“走哪条链路”。同步路径的核心是 `Segment`、`Request` 和 `TransferResult`；独立部署额外使用 `MemoryManager`，异步路径额外使用一个 handle。

| 概念 | 业务含义 |
| --- | --- |
| `DataFabric` | 顶层运行时和 composition root。持有共享 `RuntimeContext`，创建并提供 `TransferEngine` 和 `MemoryManager` |
| `TransferEngine` | 一个数据搬运运行时。负责 Segment、内存注册和传输执行 |
| `Segment` | 一个可被远端访问的数据域。由名称打开，得到 `SegmentID` |
| `Request` | 一次声明式搬运：READ/WRITE、本地地址、目标 Segment/offset、长度 |
| `TransferResult` | 一次传输操作的整体结果和逐任务快照 |
| `MemoryManager` | `DataFabric` 提供的独立分配 facade；返回可注册的 `LocalBuffer`，embedded 可不使用 |
| `TransferHandle` | 异步传输操作的句柄；只有 `TransferAsync` 路径需要显式持有 |

### 1.1 Segment、Segment 描述符和控制面

`Segment` 是一个 TransferEngine 进程向外界发布的“可访问数据域”。它可以是内存区间，也可以是文件区间。业务只看到 `SegmentID` 和 `segment_name`，但数据面真正执行 RDMA/HIXL/UCX 传输时，还需要知道对端的内存地址、长度、设备位置、RPC 地址以及传输协议相关的 key/endpoint。这些控制信息组成 `SegmentDesc`（Segment 描述符）。

控制面不是数据面，也不是 DataSystem 的对象元数据。它只解决一个问题：**给定一个 `segment_name`，如何找到当前有效的 `SegmentDesc`。** 可以把它理解成一个很小的目录：

```text
segment_name  ->  SegmentDesc
```

`SegmentDesc` 通常包含：

- Segment 名称、类型（memory/file）、machine id。
- 对端控制面 RPC 地址。
- 已注册 buffer 的地址、长度、位置（CPU/HBM/DRAM/SSD 等）。
- 支持的 Transport 类型。
- 每种 Transport 的握手信息，例如 RDMA rkey、共享内存路径、Ascend/HIXL endpoint 等。

本设计只保留两种控制面模式，名称固定为 `p2p` 和 `embedded`：

| 模式 | `OpenSegment(name)` 如何拿到描述符 |
| --- | --- |
| `p2p` | 把 `segment_name` 当作对端可达的 `ip:port`，通过 TE 自己的控制面 RPC 向对端请求描述符 |
| `embedded` | 宿主注入 `SegmentDescProvider`，由宿主 adapter 通过已有控制面（例如 worker RPC）获取描述符 |

不再支持 TE 自带的 etcd/Redis/HTTP 中心目录，也不提供 `metadata_servers` 配置。中心目录带来的额外部署、运维和一致性成本不在本设计范围内。

在 `p2p` 模式下，本地 Segment 名称通常就是本机控制面地址，例如 `10.0.0.2:22000`；TE 会启动自己的控制面 RPC。在 `embedded` 模式下，TE 不启动控制面 RPC，完全复用宿主的 RPC。

`OpenSegment` 是“按名称获取描述符”的路径。`embedded` 模式下，`SegmentDescProvider` 返回描述符 blob 后，由 TE 内部完成解码和 Segment 注册；业务层不接触 blob，也不负责导入描述符。

DataSystem 已经有对象目录、worker 路由和副本选择，因此 TE 的控制面不应重复承担对象语义。DataSystem 只需要把对象位置转换成 `SegmentID + target_offset`；`segment_name` 如何解析由 TE 的 `OpenSegment` 或 DataSystem 自己的控制面完成。

### 1.2 嵌入宿主进程：embedded control plane

当 TE 嵌入 worker 进程时，不希望 TE 再启动一套控制面 RPC。推荐把“描述符如何传输”从 TE 中拆出去，只保留一个很窄的描述符获取接口：

```cpp
struct GetSegmentDescOptions {
    uint64_t deadline_ns = 0;  // 绝对单调时钟；0 表示由宿主 adapter 使用默认超时
};

class SegmentDescProvider {
public:
    virtual ~SegmentDescProvider() = default;

    // 返回 versioned、opaque 的 SegmentDesc blob；TE 不关心它来自
    // worker RPC、DataSystem master 还是本地缓存。
    virtual Status GetSegmentDesc(const std::string &segment_name,
                                  std::string *descriptor_blob,
                                  const GetSegmentDescOptions &options) = 0;
};
```

`EngineConfig` 增加一个可选注入：

```cpp
struct EngineConfig {
    // ...
    std::string local_segment_name;
    std::shared_ptr<SegmentDescProvider> segment_desc_provider;
};
```

行为约定：

- `segment_desc_provider != nullptr` 时进入 `embedded` 模式：TE 不启动自己的控制面 RPC；`OpenSegment(name)` 调用 `provider->GetSegmentDesc()` 拿到描述符 blob，随后由 TE 内部解码并导入。
- 远端描述符的导入是 `OpenSegment` 的内部步骤，不再暴露 `ImportRemoteSegment` 一类的公开函数。
- worker 侧只需要做两个 adapter：
  - 服务端 adapter：worker RPC handler 调用 adapter-only 的 `ExportLocalSegmentDesc()`，把返回的 blob 放进 worker 自己的 RPC 响应。
  - 客户端 adapter：实现 `SegmentDescProvider`，通过 worker 已有的 RPC client 请求对端描述符，再把 blob 返回给 TE。
- TE 公开头文件不包含 worker、brpc、protobuf 或 DataSystem master/worker 类型；依赖方向是 `worker adapter -> TE`，不是 `TE -> worker`。

这样 worker 的鉴权、租户、超时、连接复用、服务注册和生命周期都留在 worker 侧；TE 只负责“描述符编码/解码”和“拿到描述符后如何建立数据面”。

### 1.3 DataFabric、TransferEngine 与 MemoryManager

独立部署时，调用方仍需要一个能分配“适合传输的内存”的入口，但这个入口不应该长在 `TransferEngine` 上。原因是分配策略和传输执行是两个独立关注点，而它们又必须共享同一套运行时资源：

- `RuntimeContext`（内部）：持有 Transport registry、device context、allocator registry 和内存池，是唯一的资源所有者。
- `DataFabric`：唯一的 composition root。创建并持有 `RuntimeContext`、`TransferEngine` 和 `MemoryManager`，负责生命周期与资源共享。
- `MemoryManager`：`RuntimeContext` 的分配 facade，负责 `location`、设备选择、pinned 内存、SHM/GVA 等分配策略，返回 `LocalBuffer`。
- `TransferEngine`：`RuntimeContext` 的传输 facade，负责把 `LocalBuffer` 或外部 buffer 注册给 Transport，并执行传输。
- `embedded`：worker/DataSystem 直接注册自己已有的 buffer，不强制使用 `MemoryManager`。
- `MemoryManager` 不是独立 runtime，也不是全局单例；它由 `DataFabric` 创建并共享同一个 `RuntimeContext`，避免重复发现设备、重复建 allocator 或分裂内存池。
- `MemoryManager` 和 `TransferEngine` 是同一 runtime 上的两个公共视图，底层资源不复制。

后续支持 GVA/直访的 `MemoryEngine`（类似 obmm/memfabric）也挂在同一个 `DataFabric` 下，作为第三个 facade 共享同一 `RuntimeContext` 和 `ResourceRegistry`。P0 不冻结 `MemoryEngine` 接口，但预留这个扩展点，避免未来再起一套 runtime 或分配器。

#### MemoryEngine 与 MemoryManager 的关系

`MemoryEngine` 负责“池化内存和受控直接访问”，包括 GVA/同址映射、OBMM/MemFabric 类能力、视图（View）、访问权（Lease）和回收协调；`MemoryManager` 只负责分配和释放。两者不是替代关系：

- `MemoryManager` 提供底层 `LocalBuffer`，可以服务于 TE 的中转区，也可以作为 ME 的分配来源。
- `MemoryEngine` 在此之上管理内存池、共享身份、地址域、映射和访问生命周期。
- 二者都挂在 `DataFabric` 下，共享 `RuntimeContext`、`ResourceRegistry` 和设备能力，不各自建立 allocator 或设备上下文。
- P0/P1/P2 只冻结 `MemoryManager` 和 `TransferEngine`；`MemoryEngine` 的公开 API 后续单独评审，但 `DataFabric` 的持有关系现在就要按这个方向设计。

`LocalBuffer` 会携带分配位置、后端元数据和所属 runtime token，并负责释放内存。`TransferEngine::RegisterLocalMemory` 接收它后只保存注册关系，不接管所有权；跨 runtime 的 `LocalBuffer` 返回 `K_INVALID`。调用方必须先 `UnregisterLocalMemory`，再销毁 `LocalBuffer`。

业务调用路径固定为：

1. 创建 `DataFabric` 并确认 `Available()`；通过它取得 `TransferEngine`，需要分配时再取得 `MemoryManager`。
2. 由调用方分配本地缓冲区，并通过 `RegisterLocalMemory` 注册给引擎；独立部署可以先用同一个 `DataFabric` 下的 `MemoryManager` 分配 `LocalBuffer`。
3. 打开目标 Segment。
4. 简单路径直接调用 `TransferSync`；需要保留在途操作或做流水线时，调用 `TransferAsync` 得到 `TransferHandle`。
5. 用 `Wait` 等待或轮询：`-1` 无限等待，`0` 立即返回快照，`>0` 有界等待。
6. 任务全部进入终态后释放 handle、关闭 Segment、注销内存。

公开 API 中不出现：

- `installTransport`、`uninstallTransport`、后端工厂或后端选择器。
- HIXL、UCX、RoCE、HCCS 等具体后端类型。
- 对象键、对象版本、对象布局、pin 凭证。
- Worker 内部地址、protobuf 类型。
- 任何临时票据对象。本设计统一使用 `TransferResult`。

`transport_hint` 是唯一的可选路径提示，默认值为 `UNSPEC`。它只影响首次选路，不改变请求语义；DataSystem 正常调用不应依赖它。

`TransferSync` 是默认入口：调用方只给一组 `Request`，引擎内部完成 handle 创建、提交、等待和回收。只有需要同时保留多个异步操作或做流水线时，才需要显式使用 `TransferHandle` 和 `TransferAsync`。公开 API 中没有 `BatchID`，也没有 `AllocateBatch`/`FreeBatch`。

`TransferResult` 不是 Batch 的替代品，而是一次传输操作在某个时刻的完整快照。内部可以把一次操作拆成多个 batch/子批次执行，但这些都只属于实现细节。

## 2. 典型使用方式

### 2.1 C++：READ 到本地缓冲区

```cpp
#include "datasystem/transfer/data_fabric.h"

using namespace datasystem::transfer;
using datasystem::K_RUNTIME_ERROR;
using datasystem::Status;

DataFabric fabric;
if (!fabric.Available()) {
    return Status(K_RUNTIME_ERROR, "data fabric unavailable");
}
TransferEngine &engine = fabric.Transfer();

Status st = engine.RegisterLocalMemory(dst_addr, bytes, Permission::kGlobalReadWrite);
if (!st.IsOk()) {
    return st;
}

SegmentID target = 0;
st = engine.OpenSegment(&target, segment_name);
if (!st.IsOk()) {
    engine.UnregisterLocalMemory(dst_addr, bytes);
    return st;
}

Request request{};
request.opcode = Request::OpCode::kRead;
request.source = dst_addr;
request.target_id = target;
request.target_offset = src_offset;
request.length = bytes;
request.priority = Priority::kHigh;
request.transport_hint = TransportType::kUnspec;  // runtime 选路

TransferResult result = engine.TransferSync({ request }, /*timeout_ms=*/1000);
if (!result.call_status.IsOk()) {
    // 超时等调用级错误在 call_status 中；result 仍包含逐任务状态。
    // 在确认没有 PENDING task 之前，不能复用 dst_addr。
}

for (const auto &task : result.tasks) {
    if (task.state != TransferState::kCompleted) {
        // 处理单任务失败、超时或取消。
    }
}

engine.CloseSegment(target);
engine.UnregisterLocalMemory(dst_addr, bytes);
```

### 2.2 C++：独立部署使用 MemoryManager

独立部署时，由 `MemoryManager` 分配适合传输的 `LocalBuffer`，再注册给 `TransferEngine`：

```cpp
DataFabric fabric;
TransferEngine &engine = fabric.Transfer();
MemoryManager &memory = fabric.Memory();

MemoryOptions options;
options.location = "cpu:0";
options.transport_type = TransportType::kUnspec;  // 由 MemoryManager 选择可用后端

LocalBuffer buffer;
Status st = memory.Allocate(bytes, options, &buffer);
if (!st.IsOk()) {
    return st;
}

st = engine.RegisterLocalMemory(buffer, Permission::kGlobalReadWrite);
if (!st.IsOk()) {
    memory.Free(&buffer);
    return st;
}

// Request::source 使用 buffer.Data()；传输结束后先注销，再释放 buffer。
engine.UnregisterLocalMemory(buffer);
memory.Free(&buffer);
```

`MemoryManager` 由 `DataFabric` 创建并共享同一个 runtime；embedded 模式直接注册 worker 已有 buffer，不需要 `MemoryManager`。

### 2.3 C++：异步路径 TransferAsync + TransferHandle

需要保留多个在途操作或做流水线时，才显式管理 handle：

```cpp
TransferHandle handle;
Status st = engine.TransferAsync({ request }, &handle);
if (!st.IsOk()) {
    return st;
}

TransferResult result = engine.Wait(handle, /*timeout_ms=*/1000);
if (!result.call_status.IsOk()) {
    // 超时或引擎级错误；继续查询，直到没有 PENDING task。
}
```

`TransferHandle` 是异步操作句柄。一个 handle 可以包含多个 `Request`，`Wait` 一次返回整体状态和逐任务状态。

### 2.4 C++：DataSystem 适配器

DataSystem 适配器负责对象语义，TE 只接收已经解析好的 Segment 和偏移：

```cpp
Status DataSystemTransferAdapter::Read(const ObjectRange &range, void *dst)
{
    auto pin = resource_provider_.PinRange(range);
    if (!pin.IsOk()) {
        return pin;
    }

    SegmentID segment = 0;
    Status st = engine_.OpenSegment(&segment, range.segment_name);
    if (!st.IsOk()) {
        return st;
    }

    Request request{};
    request.opcode = Request::OpCode::kRead;
    request.source = dst;
    request.target_id = segment;
    request.target_offset = range.offset;
    request.length = range.length;
    request.deadline_ns = range.deadline_ns;

    TransferResult result = engine_.TransferSync({ request }, range.timeout_ms);
    if (!result.call_status.IsOk()) {
        return result.call_status;
    }
    if (result.overall.state != TransferState::kCompleted) {
        return Status(K_RUNTIME_ERROR, "transfer task did not complete");
    }
    return Status::OK();
}
```

这段代码体现了边界：对象键、版本、副本选择、pin/unpin 和 Segment 刷新都在 DataSystem；TE 不感知对象语义，也不启动第二套对象目录。

### 2.5 Python

```python
from yr.datasystem import (
    DataFabric, TransferEngine, Request, RequestOpcode, Permission,
    TransportType, Priority, TransferState, TransferError,
    MemoryManager, MemoryOptions,
)

fabric = DataFabric()
if not fabric.available():
    raise RuntimeError("data fabric unavailable")
engine = fabric.transfer()

engine.register_local_memory(dst_addr, size, Permission.GLOBAL_READ_WRITE)
segment = engine.open_segment("10.0.0.2:22000")

request = Request(
    opcode=RequestOpcode.READ,
    source=dst_addr,
    target_id=segment,
    target_offset=src_offset,
    length=size,
    priority=Priority.HIGH,
    transport_hint=TransportType.UNSPEC,
)

result = engine.transfer_sync([request], timeout_ms=1000)
if not result.call_status.is_ok():
    # 超时等调用级错误在 call_status 中；result 仍包含逐任务状态。
    pass

for task in result.tasks:
    if task.state != TransferState.COMPLETED:
        print(task.state, task.transferred_bytes)

engine.close_segment(segment)
engine.unregister_local_memory(dst_addr, size)
```

独立部署也可以使用 `MemoryManager` 分配并以 `LocalBuffer` 注册：

```python
memory = fabric.memory()
buffer = memory.allocate(size, MemoryOptions(location="cpu:0"))
engine.register_local_buffer(buffer, Permission.GLOBAL_READ_WRITE)

# 传输完成后先注销，再释放 buffer。
engine.unregister_local_buffer(buffer)
memory.free(buffer)
```

需要异步提交时，使用 `transfer_async` + `wait`；不需要分配或释放 Batch。

```python
handle = engine.transfer_async([request])
result = engine.wait(handle, timeout_ms=1000)
```

## 3. 冻结的 C++ API

新 API 放在 `datasystem::transfer`。C++ 公开函数统一使用大驼峰，字段使用 snake_case；Python 使用 snake_case。现有 `datasystem::TransferEngine` 保持不动，作为旧接口兼容层。

```cpp
namespace datasystem::transfer {

using Status = datasystem::Status;
using SegmentID = uint64_t;

class TransferHandle;

struct GetSegmentDescOptions {
    uint64_t deadline_ns = 0;
};

// embedded 模式下由宿主注入的描述符提供者。TE 只接收 versioned、opaque 的 blob。
class SegmentDescProvider {
public:
    virtual ~SegmentDescProvider() = default;
    virtual Status GetSegmentDesc(const std::string &segment_name,
                                  std::string *descriptor_blob,
                                  const GetSegmentDescOptions &options) = 0;
};

struct EngineConfig {
    std::string local_segment_name;  // p2p 为空时自动生成 ip:port；embedded 模式必填
    std::string rpc_address;         // 仅 p2p 模式使用
    uint16_t rpc_port = 0;           // 仅 p2p 模式使用
    std::string device_name;
    // 非空时进入 embedded 模式：不启动 TE 控制面 RPC。
    std::shared_ptr<SegmentDescProvider> segment_desc_provider;
};

// 独立部署时由 MemoryManager 返回的 RAII 缓冲区；embedded 模式可不使用。
class LocalBuffer {
public:
    LocalBuffer();
    ~LocalBuffer();
    LocalBuffer(LocalBuffer &&) noexcept;
    LocalBuffer &operator=(LocalBuffer &&) noexcept;

    LocalBuffer(const LocalBuffer &) = delete;
    LocalBuffer &operator=(const LocalBuffer &) = delete;

    bool Valid() const;
    void *Data() const;
    size_t Size() const;
    const MemoryOptions &Options() const;
};

// 由 DataFabric 创建，共享其 RuntimeContext；只负责分配和释放，不负责传输。
class MemoryManager {
    friend class DataFabric;
public:
    ~MemoryManager();

    MemoryManager(const MemoryManager &) = delete;
    MemoryManager &operator=(const MemoryManager &) = delete;

    Status Allocate(size_t size, const MemoryOptions &options,
                    LocalBuffer *buffer);
    Status Free(LocalBuffer *buffer);

private:
    MemoryManager();
};

class TransferEngine {
    friend class DataFabric;
public:
    ~TransferEngine();

    TransferEngine(const TransferEngine &) = delete;
    TransferEngine &operator=(const TransferEngine &) = delete;

    bool Available() const;
    std::string GetSegmentName() const;
    std::string GetRpcServerAddress() const;
    uint16_t GetRpcServerPort() const;

    Status OpenSegment(SegmentID *handle, const std::string &segment_name);
    Status CloseSegment(SegmentID handle);
    Status GetSegmentInfo(SegmentID handle, SegmentInfo *info);

    Status RegisterLocalMemory(const LocalBuffer &buffer,
                               Permission permission = Permission::kGlobalReadWrite);
    Status UnregisterLocalMemory(const LocalBuffer &buffer);
    Status RegisterLocalMemory(void *addr, size_t size,
                               Permission permission = Permission::kGlobalReadWrite);
    Status UnregisterLocalMemory(void *addr, size_t size = 0);
    Status RegisterLocalMemory(const std::vector<void *> &addrs,
                               const std::vector<size_t> &sizes,
                               Permission permission = Permission::kGlobalReadWrite);
    Status UnregisterLocalMemory(const std::vector<void *> &addrs,
                                 const std::vector<size_t> &sizes = {});

    Status MapRemoteMemory(SegmentID peer, void *gva, size_t size,
                           TransportType type = TransportType::kUnspec);
    Status UnmapRemoteMemory(SegmentID peer, void *gva,
                             TransportType type = TransportType::kUnspec);

    // 结果型 API：直接返回 TransferResult，调用级错误在 result.call_status 中。
    TransferResult TransferSync(const std::vector<Request> &requests,
                                int64_t timeout_ms = -1);

    // 控制型 API：只表示请求是否被受理；K_OK 不代表数据已经传完。
    Status TransferAsync(const std::vector<Request> &requests,
                         TransferHandle *handle);

    Status CancelTransfer(const TransferHandle &handle, size_t task_id);
    TransferResult Wait(const TransferHandle &handle,
                        int64_t timeout_ms = -1);

private:
    TransferEngine();
    explicit TransferEngine(const std::string &config_path);
    explicit TransferEngine(const EngineConfig &config);
};

struct DataFabricConfig {
    EngineConfig engine;
};

// 唯一的 composition root：创建并持有 TransferEngine、MemoryManager 和共享 RuntimeContext。
class DataFabric {
public:
    DataFabric();
    explicit DataFabric(const std::string &config_path);
    explicit DataFabric(const DataFabricConfig &config);
    ~DataFabric();

    DataFabric(const DataFabric &) = delete;
    DataFabric &operator=(const DataFabric &) = delete;

    bool Available() const;
    TransferEngine &Transfer();
    MemoryManager &Memory();
};

}  // namespace datasystem::transfer
```

约定：

- `TransferSync` 是默认入口：内部创建 handle、提交、等待和回收，调用方不需要感知 handle 生命周期。
- `TransferAsync` 只在请求被受理后返回 handle；`Status::IsOk()` 只表示受理成功，不表示传输完成。调用方用 handle 查询、等待或取消。
- `Wait` 是唯一的结果查询/等待入口：`timeout_ms == -1` 无限等待，`0` 立即返回当前快照，`>0` 表示调用级等待上限。
- `Wait` 直接返回 `TransferResult`，调用级错误在 `result.call_status` 中，不再使用出参。
- `TransferSync` 没有返回 handle，因此 `timeout_ms == 0` 不适用，返回 `K_INVALID`；`-1` 表示无限等待，`>0` 表示有界等待并保证返回前排空。
- 控制面模式由配置隐式选择：未注入 `segment_desc_provider` 时为 `p2p`；注入后为 `embedded`。`embedded` 模式下 `rpc_address` 必须为空且 `rpc_port == 0`，`p2p` 模式下 `segment_desc_provider` 必须为空；混用返回 `K_INVALID`。
- `segment_desc_provider != nullptr` 时进入 `embedded` 模式：`OpenSegment` 通过 provider 获取描述符 blob，并由 TE 内部解码和导入；TE 不启动自己的控制面 RPC。
- `ImportRemoteSegment` 不属于公开 API。`embedded::ExportLocalSegmentDesc` 仅用于宿主服务端 adapter 生成响应 blob，不属于业务 API；网络传输由宿主 adapter 负责。
- `TransferHandle` 是 move-only 的 RAII 句柄，公开 API 不提供 `FreeTransferBatch` 一类的释放函数。销毁一个已经进入终态的 handle 只释放本地引用；仍有 `PENDING` task 时销毁 handle 不会隐式取消，引擎会保留内部 operation 直到终态。

### 3.1 embedded adapter-only API

下面的接口不属于业务 API，只给 `embedded` 模式下宿主控制面的服务端 RPC handler 使用，声明在独立的集成头文件中：

```cpp
// datasystem/transfer/embedded.h
namespace datasystem::transfer::embedded {

// 序列化当前本地 SegmentDesc，不发起网络请求。
// 业务模块不应调用；TE 自身也不依赖 worker/brpc/protobuf 类型。
Status ExportLocalSegmentDesc(const TransferEngine &engine,
                              std::string *segment_desc_blob);

}  // namespace datasystem::transfer::embedded
```

## 4. 冻结的 Python API

Python 名称沿用 TENT pybind 的风格。C++ 的 `TransferSync`/`TransferAsync` 对应 `transfer_sync`/`transfer_async`。Python 同样不暴露 Batch；`transfer_async` 返回一个 `TransferHandle`，由 Python 对象生命周期管理。

`embedded` 是 C++ 嵌入模式；Python 只使用 `p2p` 模式，不要求实现 `SegmentDescProvider`。

```python
class LocalBuffer:
    def valid(self) -> bool: ...
    def data(self) -> int: ...
    def size(self) -> int: ...
    def location(self) -> str: ...


class MemoryManager:
    def allocate(self, size: int,
                 options: Optional[MemoryOptions] = None) -> LocalBuffer: ...
    def free(self, buffer: LocalBuffer) -> None: ...


class DataFabric:
    def __init__(self, config_path: Optional[str] = None,
                 config: Optional[DataFabricConfig] = None): ...
    def available(self) -> bool: ...
    def transfer(self) -> TransferEngine: ...
    def memory(self) -> MemoryManager: ...


class TransferEngine:
    def available(self) -> bool: ...
    def get_segment_name(self) -> str: ...
    def get_rpc_server_address(self) -> str: ...
    def get_rpc_server_port(self) -> int: ...

    def open_segment(self, segment_name: str) -> SegmentID: ...
    def close_segment(self, handle: SegmentID) -> None: ...
    def get_segment_info(self, handle: SegmentID) -> SegmentInfo: ...

    def register_local_buffer(self, buffer: LocalBuffer,
                              permission: Permission = Permission.GLOBAL_READ_WRITE) -> None: ...
    def unregister_local_buffer(self, buffer: LocalBuffer) -> None: ...
    def register_local_memory(self, addr: int, size: int,
                              permission: Permission = Permission.GLOBAL_READ_WRITE) -> None: ...
    def unregister_local_memory(self, addr: int, size: int = 0) -> None: ...

    def map_remote_memory(self, peer: SegmentID, gva: int, size: int,
                          type: TransportType = TransportType.UNSPEC) -> None: ...
    def unmap_remote_memory(self, peer: SegmentID, gva: int,
                            type: TransportType = TransportType.UNSPEC) -> None: ...

    def transfer_sync(self, requests: Sequence[Request],
                      timeout_ms: int = -1) -> TransferResult: ...
    def transfer_async(self, requests: Sequence[Request]) -> TransferHandle: ...
    def cancel_transfer(self, handle: TransferHandle, task_id: int) -> None: ...

    def wait(self, handle: TransferHandle,
             timeout_ms: int = -1) -> TransferResult: ...
```

Python 分两类接口：

- `transfer_async`、`cancel_transfer` 等控制操作失败时抛 `TransferError`；`transfer_async` 成功只表示请求被受理，不表示传输完成。
- `transfer_sync`、`wait` 直接返回 `TransferResult`；超时等调用级错误在 `result.call_status` 中，不抛异常。逐任务状态在 `result.tasks` 中。
- `wait(handle, -1)` 无限等待，`wait(handle, 0)` 立即返回当前快照，`wait(handle, timeout_ms > 0)` 有界等待。

`TransferResult.call_status` 是 Python 的 `Status` 对象，可直接调用 `is_ok()`、`is_error()` 和 `to_string()`。

## 5. 行为契约

### 5.1 生命周期

- `DataFabric` 构造完成后，只有 `Available() == true` 才能取得 `TransferEngine`/`MemoryManager` 并使用。
- `DataFabric` 析构会释放共享 runtime；通过 `Transfer()`/`Memory()` 取得的引用只在 `DataFabric` 生命周期内有效。调用方仍应先完成 `TransferHandle`、Segment 和内存的显式释放。
- `OpenSegment` 对同一名称返回稳定句柄；`CloseSegment` 后该句柄失效。
- 仍有 `TransferHandle` 引用某个 Segment 时，`CloseSegment` 返回 `K_NOT_READY`；handle 仍有 `PENDING` task 时，引擎延迟回收其内部 operation。
- `embedded` 模式的远端描述符由 `SegmentDescProvider` 获取，`OpenSegment` 内部完成解码和导入。服务端 adapter 只使用 `embedded::ExportLocalSegmentDesc` 生成响应 blob；业务 API 不暴露导出/导入函数。

### 5.2 本地内存

- `TransferEngine` 不分配业务内存；本地缓冲区由调用方或宿主 worker 负责分配和释放，TE 只通过 `RegisterLocalMemory`/`UnregisterLocalMemory` 管理注册关系。
- 独立部署可通过 `fabric.Memory()` 获得共享同一 `RuntimeContext` 的 `MemoryManager`，再用 `Allocate` 获得 `LocalBuffer`；`embedded` 模式可以直接注册 worker 已有的 raw buffer，不要求使用 `MemoryManager`。
- `LocalBuffer` 由 `MemoryManager` 或调用方持有；注册到 TE 后仍由原持有者负责生命周期，必须先注销再 `Free`/析构。
- `LocalBuffer` 绑定创建它的 runtime；把 A 引擎创建的 `LocalBuffer` 注册到 B 引擎返回 `K_INVALID`。
- `MemoryOptions` 在分配阶段只使用 `location`、`transport_type` 和 `global_address` 等分配相关字段；`permission` 等注册策略在 `RegisterLocalMemory` 时生效。
- `RegisterLocalMemory` 成功后，才能提交引用该范围的请求。
- `UnregisterLocalMemory` 前必须确认相关 task 已进入终态；无法确认时返回 `K_NOT_READY`。
- 同一范围重复注册、重叠注册或长度不一致属于 `K_INVALID`。`size == 0` 的注销表示注销该地址对应的完整已注册范围。
- `MapRemoteMemory` 成功后，调用方负责同步自己的 kernel 和 transfer；`UnmapRemoteMemory` 前必须结束所有访问。P1 不支持时返回 `K_NOT_SUPPORTED`。
- TE 内部如果需要 staging/scratch 缓冲区，由 runtime 自行管理，不暴露为业务 API。

### 5.3 Request 语义

- `kRead`：从 `<target_id, target_offset>` 读取 `length` 字节到本地 `source`。
- `kWrite`：从本地 `source` 写入 `<target_id, target_offset>` 指向的远端范围。
- `source` 必须已注册；`target_id` 必须由 `OpenSegment` 获得。
- `length == 0`、空 `source`、越界范围或非法 `target_id` 返回 `K_INVALID`。
- `transport_hint == kUnspec` 时由 runtime 选路；非 `kUnspec` 只固定首次尝试，失败后的重选仍由 runtime 负责。
- `deadline_ns` 是绝对单调时钟时间戳，`0` 表示不设置请求级截止时间。

### 5.4 状态模型：Status、TransferState、TransferTaskStatus 和 TransferResult

`TransferHandle` 是异步操作句柄，不是数据单位。`TransferSync` 隐藏它；只有 `TransferAsync` 高级路径需要显式持有。

- `TransferSync(requests, timeout_ms)` 内部创建 handle、提交、等待并回收，调用方不需要感知 handle 或内部 batch。
- `TransferSync` 没有把 handle 交给调用方，因此它不允许带着 `PENDING` task 返回。即使等待超过 `timeout_ms`，它也应先请求取消并继续等待排空，再返回最终快照；`timeout_ms` 是取消/等待目标，不保证硬超时返回。
- `TransferAsync(requests, &handle)` 只负责受理，不等待数据完成。一个 handle 对应一次提交；空数组返回 `K_INVALID`。
- `TransferHandle` 持有 Segment 和已注册内存的引用。丢弃 handle 不代表取消已经下发的操作，调用方应先用 `Wait` 确认终态，再复用缓冲区。

`TransferResult` 是一次查询或等待的快照，包含三部分：

- `call_status`：这次 API 调用本身是否成功。它是调用级 `Status`，例如 `K_OK`、`K_INVALID`、`K_RPC_DEADLINE_EXCEEDED`。
- `overall`：所有 task 的聚合状态，类型是 `TransferTaskStatus`。
- `tasks`：每个 `Request` 对应的逐任务状态，类型是 `TransferTaskStatus`。

四个层次不要混用：

| 类型 | 回答的问题 | 出现位置 |
| --- | --- | --- |
| `Status` | 这次 API 调用是否成功？ | 控制型 API 的返回值；`TransferResult.call_status` |
| `TransferState` | 这个 task 当前走到哪一步？ | `TransferTaskStatus.state` |
| `TransferTaskStatus` | 这个 task 的进度快照是什么？ | `TransferResult.overall`、`TransferResult.tasks[i]` |
| `TransferResult` | 这次传输操作当前的完整快照是什么？ | `TransferSync`、`Wait` 的返回值 |

为什么 `Wait` 直接返回 `TransferResult`：等待的目的就是取得结果，超时也只是“这次等待调用没有在时限内完成”，适合放在 `call_status`；如果改成 `Status Wait(..., TransferResult*)`，调用方需要同时处理返回码和出参，两个错误通道反而更容易漏判。

为什么 `TransferAsync` 不返回 `TransferResult`：提交成功时还没有任何数据面结果。把 handle 和一堆 `PENDING` 快照塞进 `TransferResult`，会让“受理结果”和“传输结果”混在一起；因此 `TransferAsync` 只返回受理 `Status`，handle 通过出参给出，真正的结果由后续 `Wait` 返回。

`TransferTaskStatus` 只描述数据面进度：

- `state`：`INITIAL`、`PENDING`、`COMPLETED` 等。
- `transferred_bytes`：已确认完成传输的字节数下界。
- `error`：task 级错误详情；只有 `INVALID`、`CANCELED`、`TIMEOUT`、`FAILED` 等失败/终止状态才有意义，其他状态为 `K_OK`。它和 `call_status` 不是一回事。

因此 `call_status` 和 `overall` 不能混用：查询成功但数据传输失败时，`call_status == K_OK`，`overall.state == FAILED`。

其他约定：

- `tasks` 的顺序与提交顺序一致，`tasks.size()` 等于已提交请求数。
- `overall` 按严重程度聚合：`FAILED > TIMEOUT > CANCELED > INVALID > PENDING > COMPLETED/INITIAL`。全部任务完成时才是 `COMPLETED`。
- `overall.transferred_bytes` 是所有 task 的已确认字节数之和；`overall.error` 取最严重 task 的 `error`，全部正常时为 `K_OK`。

状态定义：

| 状态 | 含义 |
| --- | --- |
| `INITIAL` | 尚未开始 |
| `PENDING` | 引擎仍可能访问该请求的内存 |
| `INVALID` | 参数、权限或范围非法 |
| `CANCELED` | 任务被取消 |
| `COMPLETED` | 数据已交付 |
| `TIMEOUT` | 请求级截止时间已到 |
| `FAILED` | 传输失败，且未进入上述终态 |

只有 `INVALID`、`CANCELED`、`COMPLETED`、`TIMEOUT`、`FAILED` 是终态。`INITIAL` 和 `PENDING` 不是终态；在 `PENDING` 时释放或复用缓冲区是未定义行为。

### 5.5 等待、超时和取消

`Wait(handle, timeout_ms)` 是唯一的结果查询/等待入口，返回 `TransferResult`。`timeout_ms` 的语义统一如下：

| `timeout_ms` | `Wait` 的行为 |
| --- | --- |
| `-1` | 一直等待，直到所有 task 进入终态 |
| `0` | 立即返回当前快照，不等待、不主动取消 |
| `>0` | 最多等待指定毫秒；超时后请求取消未下发 task，并要求在途 task 停止 |

因此轮询不再需要单独的查询接口，直接用 `Wait(handle, 0)`。

- `Wait(handle, 0)` 的 `call_status == K_OK` 只表示查询成功；`overall`/`tasks` 仍可能是 `PENDING` 或 `FAILED`。
- `Wait(handle, -1)` 返回时所有 task 都已进入终态；`call_status == K_OK` 表示等待成功，不表示所有 task 都成功。
- `Wait(handle, >0)` 超时时，`call_status` 返回 `K_RPC_DEADLINE_EXCEEDED`，`result.overall` 和 `result.tasks` 仍应填充当前可见状态；调用方必须继续用同一个 handle 查询，直到没有 `PENDING` 才能复用缓冲区。
- `TransferSync` 没有返回 handle，因此不能把“超时”直接等同于“可以复用缓冲区”。实现必须先完成取消/排空再返回；这是 P1 后端必须满足的 quiescence 契约。
- `TransferSync` 的 `timeout_ms == 0` 不适用，返回 `K_INVALID`；它只接受 `-1` 或 `>0`。
- `CancelTransfer` 是尽力而为且幂等；返回 `K_OK` 只表示取消请求已受理，不表示任务已进入终态。

### 5.6 错误模型

C++ 的返回类型由“这个 API 是否能直接给出传输结果”决定，而不是所有函数都返回 `Status`：

| API | 返回类型 | 含义 |
| --- | --- | --- |
| `TransferSync` | `TransferResult` | 等待到终态后返回调用状态和逐任务结果 |
| `TransferAsync` | `Status` + 出参 `TransferHandle` | 只表示是否受理；此时还没有传输结果 |
| `Wait` | `TransferResult` | 唯一查询/等待入口；超时策略由 `timeout_ms` 决定 |
| `CancelTransfer` | `Status` | 只表示取消请求是否受理 |
| Segment/内存操作 | `Status` | 纯控制操作，成功时没有传输结果负载 |

`Status` 错误码至少覆盖：

| 错误码 | 使用场景 |
| --- | --- |
| `K_INVALID` | 参数、范围、权限或生命周期非法 |
| `K_NOT_READY` | 仍有 PENDING task，暂不能释放/注销 |
| `K_NOT_SUPPORTED` | 当前后端不支持该操作 |
| `K_NOT_AUTHORIZED` | Segment 或内存权限不足 |
| `K_RPC_DEADLINE_EXCEEDED` | `TransferSync`/`Wait` 的 `call_status` 超时 |
| `K_RUNTIME_ERROR` | 引擎内部错误 |
| `K_RDMA_ERROR` | RDMA/UCX 数据面错误 |

逐任务失败不使 `call_status` 变成失败；它体现在 `TransferResult.overall`、`TransferResult.tasks[i].state` 和 `TransferResult.tasks[i].error` 中。只有查询/等待本身失败、超时或引擎不可用才使 `call_status` 非 `K_OK`。`Status` 是调用级错误对象，`TransferState` 是数据面生命周期枚举，两者不是同一层概念。

Python 的 `transfer_sync`、`wait` 返回 `TransferResult`；`transfer_async`、`cancel_transfer` 失败时抛 `TransferError`。

### 5.7 并发约束

- `TransferEngine` 的 Segment、内存和 handle 管理调用可以跨线程并发。
- 同一个 `TransferHandle` 的 `CancelTransfer`、`Wait` 不允许并发调用。
- `RegisterLocalMemory`、`UnregisterLocalMemory`、`OpenSegment`、`CloseSegment` 与引用同一资源的在途任务之间存在生命周期约束，不能绕过状态检查并发释放。

## 6. 与 DataSystem 的接入边界

| 能力 | DataSystem | TransferEngine |
| --- | --- | --- |
| 对象键、版本、布局 | 负责 | 不感知 |
| 对象范围 pin/unpin | 负责 | 只保证请求期间不释放已注册内存 |
| 业务内存分配与释放 | 负责；独立部署可由 `MemoryManager` 承担 | 不负责，只注册/注销已有内存 |
| 副本选择、对象目录 | 负责 | 不负责 |
| Segment 名称、刷新和失效处理 | 负责 | 只按名称打开/关闭 |
| Segment 描述符传输 | 负责（复用 worker RPC） | 通过 `SegmentDescProvider` 消费描述符 |
| 控制面 RPC server | 负责启动、鉴权、生命周期 | `embedded` 模式下不启动 |
| 传输路径、切片、重试、选路 | 不负责 | 负责 |
| TCP/UB fallback | 负责 | P0/P1/P2 不改变 |
| TransferHandle 生命周期 | 适配器负责 | 提供 API 和状态 |

推荐接入方式：

1. DataSystem 适配器把对象位置转换成 `SegmentID + target_offset`。
2. 对象版本、pin、副本选择和对象失效仍留在 DataSystem。
3. P1 把 Ascend/HIXL 作为 TE runtime 内部 Transport 接入；DataSystem 不包含 HIXL 头文件。
4. P2 把 UCX/RDMA 作为另一个内部 Transport 接入；同一份 `Request` 和 `TransferResult` 不变。
5. 先选择一个读路径做灰度，不影响 TCP/UB 旧链路；验证后再扩展到批量读写。
6. DataSystem 在 worker 内创建 `DataFabric`，使用 `embedded` 模式复用已有的控制面和 Segment 命名，不启动第二套 TE 对象目录。
7. worker adapter 实现 `SegmentDescProvider`，用现有 worker RPC 拉取描述符；worker RPC handler 调用 `embedded::ExportLocalSegmentDesc` 提供本地描述符。TE 不 include worker/brpc/protobuf 头文件。

## 7. 当前设计还差什么

P0 不是“只画一个接口”，还需要补齐以下基础件：

1. **统一状态类型**：新 API 已冻结为 `datasystem::Status`/`StatusCode`；现有子项目内部的 `Result`/`ErrorCode` 需要提供一一映射。`Wait` 超时需要稳定的超时错误码；当前暂用 `K_RPC_DEADLINE_EXCEEDED`，P0 实现前应确认是否新增更准确的 transfer timeout 码。
2. **公共头文件**：新增 `datasystem::transfer` 的 `data_fabric.h`、`transfer_engine.h`、`memory_manager.h`、`types.h`、`status.h`，并保证旧 `datasystem::TransferEngine` 的头文件不被污染。
3. **Python 绑定**：确定模块路径、异常层级、`TransferResult` 的构造和 `TransferError.status` 的映射；C++ 重载在 Python 中拆成固定名字，不能靠返回类型分派。
4. **Segment 适配层**：DataSystem 的 worker/对象位置如何映射成稳定的 `segment_name`，以及 Segment 失效后如何重新打开，需要单独定义。`embedded` 模式还要定义 `SegmentDescProvider` 的 deadline、错误映射、缓存/刷新和 worker RPC 方法。
5. **TransferHandle 状态机骨架**：即使 P0 不接数据面，也要有 handle 生命周期、task 下标、状态聚合、超时和取消的空实现/回环实现，避免 P1 接 HIXL 时再改公开语义。特别是 `TransferSync` 的“超时后仍需排空”语义要有可验证的回环实现。
6. **兼容包装**：现有 `Initialize`、`RegisterMemory`、`TransferSyncRead`、`BatchTransferSyncRead` 保留；新旧 API 的调用关系要明确，避免两套注册表和两套连接缓存。
7. **MemoryManager 与共享 RuntimeContext**：定义 host/pinned/SHM/device 分配器的选择和错误码，确保 MemoryManager、TransferEngine 和内部 staging 共用同一 allocator registry、device context 和内存池。P0 至少提供 host 内存回环实现，P1 再接 HIXL/NPU。必须验证 `Allocate -> Register -> Unregister -> Free` 的顺序，以及 `LocalBuffer` 先于 `MemoryManager` 析构的场景。
8. **测试矩阵**：P0 至少覆盖参数校验、`MemoryManager`/`LocalBuffer` 生命周期、TransferHandle 生命周期、状态聚合、超时结果、Python 异常映射和 DataSystem 适配器的编译级用例。

## 8. 已冻结的决策

以下内容在本版中视为 P0 约定，后续修改需要显式升级 API 版本：

1. 采用 TENT 风格，而不是经典 TE 的“安装 Transport + 同步读写”风格。
2. 公开 API 不暴露 `installTransport`、具体后端类型或后端选择器。
3. 结果对象统一叫 `TransferResult`。
4. 同步入口叫 `TransferSync`，异步提交入口叫 `TransferAsync`；Python 对应 `transfer_sync`/`transfer_async`。
5. `Wait(handle, timeout_ms)` 是唯一的结果查询/等待入口，直接返回 `TransferResult`，不使用 `TransferResult*` 出参。
6. C++/Python 的结果型 API 都返回同一个 `TransferResult`，不按参数拆成多种返回形状。
7. `Wait` 超时是调用级错误，放在 `result.call_status`；`result.overall`/`result.tasks` 尽可能填充当前快照。调用方必须确认没有 `PENDING` 后复用缓冲区。
8. `TransferAsync` 返回 `Status` 只表示受理；`K_OK` 不代表传输完成。
9. 公开层不出现 `BatchID`、`AllocateBatch`、`FreeBatch`；Batch 只作为内部调度实现。
10. 单 task 状态类型命名为 `TransferTaskStatus`，避免和调用级 `Status` 混淆。
11. C++ 公开函数统一使用大驼峰；字段和 Python 方法使用 snake_case。
12. `OpenSegment` 内部负责远端描述符的解码和导入，不公开 `ImportRemoteSegment`。`embedded::ExportLocalSegmentDesc` 只作为宿主服务端 adapter 的集成接口，不属于业务 API；网络传输由宿主 adapter 负责，后端暂不支持时返回 `K_NOT_SUPPORTED`。
13. C++ 支持 `embedded` 控制面模式：通过 `EngineConfig::segment_desc_provider` 注入宿主实现；此时 TE 不启动自己的控制面 RPC，也不 include worker/brpc/protobuf 类型。
14. `MapRemoteMemory`/`UnmapRemoteMemory` 保留在 P0 公共接口中；后端暂不支持时返回 `K_NOT_SUPPORTED`。
15. P0 不实现数据面；P1 只接 Ascend/HIXL；P2 再接 UCX/RDMA；TCP、UB 不改。GVA/直访的 `MemoryEngine` 不在 P0-P2 实现，但保留在同一 `DataFabric` 下扩展。
16. 不实现 TE 自带的 etcd/Redis/HTTP 中心目录；控制面只支持 `p2p` 和 `embedded` 两种模式。
17. `DataFabric` 是唯一 composition root；`DataFabric::Transfer()` 和 `DataFabric::Memory()` 分别返回共享同一 `RuntimeContext` 的 `TransferEngine`/`MemoryManager`。`Allocate`/`Free` 不放在 `TransferEngine` 上。未来 GVA/直访 `MemoryEngine` 也作为同一 `DataFabric` 下的 facade，不新建 runtime。`embedded` 直接注册 worker 已有 buffer。
18. `MemoryEngine` 与 `MemoryManager` 不是同一层概念：`MemoryManager` 负责分配和释放，`MemoryEngine` 负责池化、GVA/直访、视图和访问权。两者都挂在 `DataFabric` 下并共享 `RuntimeContext`/`ResourceRegistry`。

## 9. P0 验收标准

- 简单业务路径通过 `DataFabric` 取得 `TransferEngine`，只使用 `Segment`、`Request`、`TransferResult` 就能表达一次 READ 或 WRITE，不需要感知 handle 或内部 batch。
- C++ 和 Python 都能表达 `DataFabric` 初始化、取得 TE/MM、本地内存注册、Segment 打开/关闭、`TransferSync`/`TransferAsync`、逐任务状态和整体结果。
- 独立部署可以通过 `fabric.Memory()` 获取共享 runtime 的 `MemoryManager`，分配 `LocalBuffer` 并注册给 `fabric.Transfer()`；`embedded` 不要求使用 `MemoryManager`。
- 公开 API 中没有 `installTransport`、后端选择器、对象键、protobuf 或 Worker 内部地址。
- `transport_hint` 默认 `kUnspec`，不设置时由 runtime 选路。
- `Wait` 的超时、取消和 `PENDING` 内存安全语义在 C++/Python 中一致。
- `TransferEngine` 公开 API 不包含业务内存分配/释放接口；独立部署通过 `MemoryManager` 分配 `LocalBuffer`，embedded 通过注册已有内存表达本地缓冲区。
- DataSystem 业务路径只依赖公开业务 API；`embedded` 服务端 adapter 额外依赖 `transfer/embedded.h`，但不包含 HIXL/UCX 头文件。
- `embedded` 模式可以用 fake `SegmentDescProvider` 独立测试；业务 API 不暴露描述符导出/导入函数，TE 公共头文件不包含 worker、brpc 或 protobuf 类型。
- TCP/UB 旧路径不因 P0/P1 接入产生调用链变化。

## 附录 A：C++ 类型定义

```cpp
namespace datasystem::transfer {

using Status = datasystem::Status;
using SegmentID = uint64_t;

enum class TransportType : int {
    kUnspec = 0,
    kRdma = 1,
    kShm = 3,
    kGds = 5,
    kTcp = 7,
    kAscendDirect = 8,
    kUb = 11,
    kHylink = 15,
};

enum class Permission : int {
    kLocalReadWrite = 0,
    kGlobalReadOnly = 1,
    kGlobalReadWrite = 2,
};

enum class Priority : uint8_t {
    kHigh = 0,
    kMedium = 1,
    kLow = 2,
};

struct MemoryOptions {
    std::string location = "*";
    Permission permission = Permission::kGlobalReadWrite;
    TransportType transport_type = TransportType::kUnspec;
    std::string shm_path;
    size_t shm_offset = 0;
    bool internal = false;
    uint64_t global_address = 0;
};

struct SegmentInfo {
    enum class Type { kMemory, kFile };

    struct Buffer {
        uint64_t base = 0;
        uint64_t length = 0;
        std::string location;
    };

    Type type = Type::kMemory;
    std::vector<Buffer> buffers;
};

struct Request {
    enum class OpCode { kRead, kWrite };

    OpCode opcode = OpCode::kRead;
    void *source = nullptr;
    SegmentID target_id = 0;
    uint64_t target_offset = 0;
    size_t length = 0;
    Priority priority = Priority::kHigh;
    TransportType transport_hint = TransportType::kUnspec;
    uint64_t deadline_ns = 0;
    std::string policy_name;
};

enum class TransferState {
    kInitial,
    kPending,
    kInvalid,
    kCanceled,
    kCompleted,
    kTimeout,
    kFailed,
};

struct TransferTaskStatus {
    TransferState state = TransferState::kInitial;
    size_t transferred_bytes = 0;
    // task 级错误详情；仅失败/超时/取消等状态有意义，其他状态为 K_OK。
    Status error;
};

struct TransferResult {
    // 调用级结果：只回答“这次 API 调用是否成功”。
    Status call_status;
    // 数据面结果：所有 task 的聚合快照。
    TransferTaskStatus overall;
    // 每个 Request 一个快照，顺序与提交顺序一致。
    std::vector<TransferTaskStatus> tasks;
};

}  // namespace datasystem::transfer
```

## 附录 B：Python 类型定义

```python
from dataclasses import dataclass
from enum import Enum, IntEnum
from typing import Optional, Sequence

from yr.datasystem import Status

SegmentID = int


class TransportType(Enum):
    UNSPEC = 0
    RDMA = 1
    SHM = 3
    GDS = 5
    TCP = 7
    ASCEND_DIRECT = 8
    UB = 11
    HYLINK = 15


class Permission(Enum):
    LOCAL_READ_WRITE = 0
    GLOBAL_READ_ONLY = 1
    GLOBAL_READ_WRITE = 2


class Priority(IntEnum):
    HIGH = 0
    MEDIUM = 1
    LOW = 2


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


class TransferError(RuntimeError):
    status: Status


@dataclass(frozen=True)
class EngineConfig:
    local_segment_name: str = ""
    rpc_address: str = ""
    rpc_port: int = 0
    device_name: str = ""


@dataclass(frozen=True)
class DataFabricConfig:
    engine: EngineConfig = EngineConfig()


@dataclass(frozen=True)
class MemoryOptions:
    location: str = "*"
    permission: Permission = Permission.GLOBAL_READ_WRITE
    transport_type: TransportType = TransportType.UNSPEC
    shm_path: str = ""
    shm_offset: int = 0
    internal: bool = False
    global_address: int = 0


@dataclass(frozen=True)
class SegmentBuffer:
    base: int
    length: int
    location: str


@dataclass(frozen=True)
class SegmentInfo:
    type: str
    buffers: tuple[SegmentBuffer, ...]


@dataclass(frozen=True)
class Request:
    opcode: RequestOpcode
    source: int
    target_id: SegmentID
    target_offset: int
    length: int
    priority: Priority = Priority.HIGH
    transport_hint: TransportType = TransportType.UNSPEC
    deadline_ns: int = 0
    policy_name: Optional[str] = None


@dataclass(frozen=True)
class TransferTaskStatus:
    state: TransferState
    transferred_bytes: int = 0
    error: Optional[Status] = None  # None 等价于 C++ 的 K_OK


@dataclass(frozen=True)
class TransferResult:
    call_status: Status
    overall: TransferTaskStatus
    tasks: tuple[TransferTaskStatus, ...]
```
