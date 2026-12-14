# DataFabric P0 对外 API（C++ / Python）

> 状态：P0 冻结稿。P0 只冻结公开接口和行为语义，不实现 HIXL、UCX/RDMA 数据面。
>
> 本文件冻结 `DataFabric` 顶层入口，以及其下的 Segment 公开入口、`TransferEngine`、`BufferManager` 子 API。`MemoryEngine` 进入全局架构和扩展点，但 P0 不展开其接口。
>
> 参考实现：`~/workspace/Mooncake/mooncake-transfer-engine/tent`。公开模型采用 TENT 的 Request、异步提交和状态查询模型；`Segment` 是 `DataFabric` 级共享概念，`TransferEngine` 不私有持有。一次提交由 `TransferHandle` 承载，内部切片不作为调用方概念。
>
> 阶段范围：P1 接 Ascend/HIXL，P2 接 UCX/RDMA；TCP、UB 不在 P0-P2 改造范围。GVA/直访由 `MemoryEngine` 承担，不放进 `TransferEngine`。
>
> 子模块详细设计：`transfer_engine/详细设计.md`、`segment/详细设计.md`、`buffer_manager/详细设计.md`。本文件描述公开 API 和跨模块契约。

## 1. 外部用户看到什么

`DataFabric` 对外提供四类并列能力，所有能力都由 `DataFabric` 装配和持有。`Segment` 是公开资源域；名称解析、描述符和注册关系由 `DataFabric` 内部的 Segment 实现负责，不对外暴露。

```text
DataFabric
├── Segment          公开资源域 / SegmentID / SegmentInfo
├── TransferEngine   数据搬运
├── MemoryEngine     池化内存 / GVA / View / Lease（P1+，P0 不展开）
└── BufferManager    host / device / file / disk buffer 分配与释放
```

业务模块通过 `DataFabric` 使用这些能力，只描述“把哪段数据搬到哪里”，不描述“走哪条链路”。P0 冻结 Segment 的公开入口、`TransferEngine` 和 `BufferManager`；`MemoryEngine` 出现在全局视图和 `DataFabric` 的持有关系中，本文件不展开其接口。

同步路径的核心是 `Segment` 和 `TransferEngine`；独立部署额外使用 `BufferManager`。`Request`、`TransferResult`、`TransferHandle` 是 `TransferEngine` 的输入/输出类型，不属于 DataFabric 顶层概念，详见第 3、4 章及附录 A/B。

| 概念 | 业务含义 |
| --- | --- |
| `DataFabric` | 顶层运行时和 composition root。内部装配 Segment 实现、`TransferEngine`、`BufferManager`，并为 `MemoryEngine` 预留装配位置；不向外暴露万能 `RuntimeContext` |
| `Segment` | 公开的资源域概念，用 `SegmentID` 和 `SegmentInfo` 表示；由 `DataFabric` 内部的 Segment 实现完成 peer 解析或存储定位串分派、描述符、本地 buffer 注册关系和生命周期 |
| `TransferEngine` | 数据搬运 facade。只负责传输执行、状态和取消；不拥有 buffer 注册关系 |
| `BufferManager` | 底层本地 buffer 分配 facade；覆盖 host/device/file/disk，返回可注册的 `LocalBuffer`，embedded 可不使用 |
| `MemoryEngine` | 池化内存/受控直接访问 facade；P0 不定义接口，只描述其依赖 Segment 和 `BufferManager` 的位置 |

`SegmentService` 是 `DataFabric` 的内部薄 facade，不是外部概念。它内部协调 `SegmentResolver`、`SegmentRegistry` 和 `LocalBufferRegistry`；TE/MemoryEngine 只依赖两个内部只读引用，不直接依赖 `SegmentService`。

### 1.1 Segment、SegmentInfo 和控制面

`Segment` 是 `DataFabric` 向业务发布的“可访问资源域”。业务只持有 `SegmentID`，并通过 `SegmentInfo` 读取资源类型、buffer 范围和位置等公开信息。`SegmentDesc` 是内部完整描述符，包含 Transport endpoint、rkey、设备握手信息等数据面细节，不对外暴露。

| 类型 | 可见性 | 用途 |
| --- | --- | --- |
| `SegmentInfo` | 公开 | `GetSegmentInfo` 返回的安全投影：资源类型、buffer 范围、位置和 NUMA 节点 |
| `SegmentDesc` | 内部 | 完整描述符：公共头、buffer 范围、Transport endpoint、访问凭证和 resolver payload |
| `SegmentRef` | 内部引用 | `SegmentRegistry` 返回的只读生命周期引用，TE/MemoryEngine 通过它读取 `SegmentDesc`，不是第三份描述符 |

`segmentName` 是 Segment 的公开定位串，P0 支持两类：

| 定位串示例 | 语义 | 控制面来源 |
| --- | --- | --- |
| `ip:port` | 对端 DataFabric peer | 本端控制面向该地址请求远端描述符 |
| `file://host/path` | 文件资源 | file storage resolver 解析 |
| `obs://bucket/key` | OBS 对象资源 | OBS storage resolver 解析 |
| `s3://bucket/key` | S3 对象资源 | S3 storage resolver 解析 |

`DataFabric::OpenSegment(segmentName)` 是打开 Segment 的唯一公开入口。内部将它解析为 `SegmentDesc`，注册到 `SegmentRegistry`，并返回稳定的 `SegmentID`。业务不接触 `SegmentDesc`，也不参与描述符传输。

控制面由 `SegmentConfig` 选择，只有两种模式：

| 模式 | 控制面行为 |
| --- | --- |
| `p2p` | `DataFabric` 启动自己的控制面 RPC；`ip:port` 的对端描述符通过该 RPC 获取 |
| `embedded` | 宿主注入 `SegmentDescProvider`；`DataFabric` 复用宿主已有 RPC，不启动第二套控制面服务 |

`p2p` 和 `embedded` 只影响 peer 描述符来源。`file://`、`obs://`、`s3://` 由对应的 storage resolver 解析，两种模式行为一致。DataSystem 只负责把对象位置转换为 `SegmentID + targetOffset`，不参与 Segment 内部描述符解析。

### 1.2 嵌入宿主进程：embedded control plane

嵌入 worker 时，宿主提供控制面 RPC，`DataFabric` 只实现一个很窄的描述符获取接口：

```cpp
struct GetSegmentDescOptions {
    uint64_t timeoutUs = 0;  // 0 表示由 resolver 或 provider 使用默认超时
};

class SegmentDescProvider {
public:
    virtual ~SegmentDescProvider() = default;

    // segmentName 是完整定位串；provider 通过宿主已有控制面获取序列化后的 SegmentDesc。
    virtual Status GetSegmentDesc(const std::string &segmentName,
                                  std::string *serializedDesc,
                                  const GetSegmentDescOptions &options) = 0;
};
```

`DataFabricConfig` 增加可选的 Segment 配置：

```cpp
struct SegmentConfig {
    std::string localSegmentName;
    std::string rpcAddress;   // 仅 p2p
    uint16_t rpcPort = 0;     // 仅 p2p
    std::shared_ptr<SegmentDescProvider> segmentDescProvider;
};
```

行为约定：

- `segmentDescProvider != nullptr` 时进入 `embedded` 模式：`DataFabric` 不启动内置控制面 RPC；`DataFabric::OpenSegment(name)` 把完整定位串传给 `provider->GetSegmentDesc()`。
- 宿主 adapter 负责把本地 `SegmentDesc` 序列化后放进自己的 RPC 响应。p2p 内置控制面服务和 embedded 宿主 adapter 使用同一个 `ExportLocalSegmentDesc()`，两种模式没有不同的导出语义。
- `ExportLocalSegmentDesc()` 是 Segment 控制面的 adapter 接口，不是业务 API；详细协议和序列化格式见 `segment/详细设计.md`。
- `DataFabric` 和 `TransferEngine` 的公开头文件都不包含 worker、brpc、protobuf 或 DataSystem master/worker 类型；依赖方向是 `worker adapter -> DataFabric`，不是 `DataFabric -> worker`。

worker 的鉴权、租户、超时、连接复用、服务注册和生命周期都留在 worker 侧；TE 只使用已经解析并注册好的 Segment 和 Transport。

### 1.3 分层架构与依赖边界

结论先说：**`RuntimeContext` 如果同时持有 Transport registry、device context、BufferAllocatorRegistry、内存池和 Segment registry，它本质上就是一个大合集，也是 service locator。P0 不应采用这种形态。**

`DataFabric` 的私有 `Impl` 可以持有各个组件，但这些组件不能互相传一个万能 context。组件之间只依赖具体的内部类或真正的扩展点；`DataFabric` 只负责装配和生命周期。

```mermaid
flowchart TB
    subgraph BIZ["业务 / DataSystem 适配层"]
        DS["DataSystem Adapter<br/>对象键、版本、pin、副本选择"]
    end

    subgraph PUBLIC["DataFabric 对外概念"]
        SEG["Segment<br/>公开资源域 / SegmentID / SegmentInfo"]
        TE["TransferEngine<br/>READ / WRITE / 状态 / 取消"]
        ME["MemoryEngine（P1+）<br/>Pool / GVA / View / Lease"]
        BM["BufferManager<br/>host / device / file / disk"]
    end

    subgraph INTERNAL["DataFabric 内部实现（具体类）"]
        SS["SegmentService<br/>thin facade"]
        SR["SegmentResolver<br/>peer / storage"]
        PSR["PeerSegmentResolver<br/>ip:port / p2p control RPC"]
        SPR["StorageResolverRegistry<br/>file / obs / s3"]
        SREG["SegmentRegistry<br/>SegmentID / desc / generation"]
        LREG["LocalBufferRegistry<br/>ranges / transport handles"]
        SV["SegmentRef / LocalBufferRef<br/>read-only + lifetime"]
        TR["TransportRegistry<br/>HIXL / UCX / ..."]
        AR["BufferAllocatorRegistry<br/>allocator 选择"]
        DR["DeviceRegistry<br/>CPU / NPU / NIC"]
    end

    subgraph EXT["扩展点（仅这些是接口）"]
        SDP["SegmentDescProvider<br/>embedded 宿主描述符来源"]
        SP["StorageResolver<br/>file / obs / s3"]
        TP["Transport<br/>HIXL / UCX / ..."]
        AL["BufferAllocator<br/>host / device / file / disk"]
    end

    DS --> SEG
    DS --> TE
    TE --> SEG
    TE --> SV
    TE --> TR
    ME --> SEG
    ME --> SV
    ME --> BM
    BM --> AR
    BM --> DR
    SS -. 实现 .-> SEG
    SS --> SR
    SS --> SREG
    SS --> LREG
    SR --> PSR
    SR --> SPR
    SR --> SDP
    SREG --> SV
    LREG --> SV
    LREG --> TR
    SPR --> SP
    TR --> TP
    AR --> AL
```

依赖规则：

- `DataFabric` 是唯一 composition root，负责创建、注入和销毁组件；不把自身或 `RuntimeContext` 传给业务模块。
- `Segment` 是对外概念；`SegmentService` 是内部薄 facade，协调 `SegmentResolver`、`SegmentRegistry` 和 `LocalBufferRegistry`，不暴露给业务模块。
- `TransferEngine` 通过 `SegmentRef`、`LocalBufferRef` 和 `TransportRegistry` 工作；它不直接依赖 `SegmentService`、`BufferManager` 或 `MemoryEngine`。
- `MemoryEngine` 依赖同一组 `SegmentRef` / `LocalBufferRef`、`BufferManager` 和内部 pool/mapping 实现；它不直接操作 Transport。
- `BufferManager` 位于资源层，依赖 `BufferAllocatorRegistry` 和 `DeviceRegistry` 两个具体内部类，是 TE/MemoryEngine 之下的一层；TE 不直接分配 buffer。
- `SegmentResolver` 依赖 `PeerSegmentResolver`、`StorageResolverRegistry` 和可选的 `SegmentDescProvider`；它只区分 peer 定位串和存储定位串，不解析 storage resolver 的路径。
- `LocalBufferRegistry` 在注册/注销时协调 `TransportRegistry`，由各 Transport 完成本地 buffer pin/register；它不依赖 `BufferManager`。
- `StorageResolver` 只表示存储定位串到 `SegmentDesc` 的解析扩展点，不处理 `ip:port`；`SegmentDescProvider` 只用于 `embedded` 模式的 peer 描述符来源。两者都不属于 TE，也不影响数据面接口。
- 不存在跨模块共享的 `RuntimeContext` 或 `ResourceRegistry`。

只有真正的扩展点才定义接口；内部协作全部使用具体类或值类型，避免 `Ixxx` 泛滥：

| 类别 | 组件 | 形式 | 职责 |
| --- | --- | --- | --- |
| 对外概念 | `Segment` | 句柄/值 | 业务看到的资源域、`SegmentID` 和 `SegmentInfo` |
| 对外 facade | `TransferEngine` | 具体类 | 数据搬运、状态、取消 |
| 对外 facade | `BufferManager` | 具体类 | host/device/file/disk buffer 分配与释放 |
| 内部 facade | `SegmentService` | 具体类 | 协调 resolver、registry 和 buffer registry |
| 内部实现 | `SegmentResolver` | 具体类 | 把 peer 或存储定位串解析成 `SegmentDesc` |
| 内部实现 | `SegmentRegistry` | 具体类 | `SegmentID -> SegmentRecord`、generation 和引用计数 |
| 内部实现 | `LocalBufferRegistry` | 具体类 | 本地 buffer 注册关系和 Transport 注册句柄 |
| 内部只读引用 | `SegmentRef` / `LocalBufferRef` | 具体类 | 供 TE/MemoryEngine 读取描述符并持有生命周期 |
| 内部实现 | `PeerSegmentResolver` | 具体类 | 解析 `ip:port`，通过 p2p 控制面获取 DataFabric peer 的描述符 |
| 内部实现 | `StorageResolverRegistry` | 具体类 | 按 scheme 选择 file/obs/s3 storage resolver，不解释后续路径 |
| 内部实现 | `TransportRegistry` | 具体类 | 选择、创建和回收 Transport |
| 内部实现 | `BufferAllocatorRegistry` | 具体类 | host/device/file/disk BufferAllocator 的注册与选择 |
| 内部实现 | `DeviceRegistry` | 具体类 | CPU/NPU/NIC 设备发现和 device context |
| 扩展点 | `SegmentDescProvider` | 接口 | embedded 模式下由宿主控制面获取 peer 描述符 |
| 扩展点 | `StorageResolver` | 接口 | 解析 `file://`、`obs://`、`s3://` 等定位串并返回 `SegmentDesc` |
| 扩展点 | `Transport` | 接口 | HIXL、UCX/RDMA 等数据面后端 |
| 扩展点 | `BufferAllocator` | 接口 | host/device/file/disk buffer 分配后端 |

`Transport` 是内部数据面扩展点，RDMA/UCX、HiXL 和 UB 统一实现；完整接口和注册/取消契约见 `transfer_engine/详细设计.md` 第 6 节。

`DataFabric::RegisterLocalBuffer`/`RegisterLocalMemory` 是 Segment 注册关系的公开入口，内部调用 `SegmentService -> LocalBufferRegistry -> TransportRegistry`；TE 和 MemoryEngine 只消费 `SegmentRef` / `LocalBufferRef`，不拥有注册表内部数据结构。

#### 1.3.1 Segment 和 buffer 的归属

`Segment` 是 `TransferEngine`、`MemoryEngine`、`BufferManager` 共同使用的资源域：

| 角色 | 对 Segment 的职责 |
| --- | --- |
| `Segment` | 对外句柄/值，业务只持有 `SegmentID`、读取 `SegmentInfo` |
| `SegmentService`（内部） | 薄 facade；协调 `SegmentResolver`、`SegmentRegistry` 和 `LocalBufferRegistry` |
| `BufferManager` | 分配 `LocalBuffer`；不决定 Segment 语义，只提供可注册的资源 |
| `TransferEngine` | 使用 `SegmentID` 作为目标地址空间，执行 READ/WRITE |
| `MemoryEngine` | 使用同一个 `SegmentID` 建立 GVA/View/Lease，不另起一套 Segment |

本地 Segment 由 `DataFabric` 内部的 `SegmentRegistry` 创建；`BufferManager` 分配的 buffer 通过 `LocalBufferRegistry` 挂到本地 Segment。远端 Segment 由 `DataFabric::OpenSegment` 获取，TE 只读其中的传输描述符，MemoryEngine 只读其中的映射/访问描述符。两者看到的是同一个 Segment 的不同视图。

`LocalBuffer` 是 move-only 的非 owning 句柄，携带分配位置、资源类型、后端元数据和所属 `DataFabric` token。`BufferManager` 负责分配和释放；`DataFabric` 通过 `LocalBufferRegistry` 维护注册关系，并在注册/注销时协调 `TransportRegistry`。`TransferEngine` 只读取已注册 buffer，不接管所有权。调用方必须先注销，再 `Free`；析构句柄本身不释放资源。

注册/注销属于 Segment 资源关系变更，由 `DataFabric` 维护；`TransferEngine` 只消费注册结果，`MemoryEngine` 复用同一套注册关系。

#### 1.3.2 BufferManager 的职责边界

`BufferManager` 覆盖 host memory、device memory、file range 和 disk-backed range：

- `Buffer` 是统一的可注册资源单位，可以是 host memory、device memory、file range 或 disk-backed range。
- `BufferManager` 只负责分配/释放和 BufferAllocator 选择，不负责传输、映射或 Segment 语义。

#### 1.3.3 MemoryEngine 的潜在场景

`MemoryEngine` 是 GVA/池化/受控直接访问层，与 `TransferEngine` 并列。它复用内部 Segment 实现和 `BufferManager`，对外提供内存视图和访问权；搬运请求由 `TransferEngine` 提供。P0 不冻结其接口，但需要明确它要服务的场景：

- **EmbeddingTable / embedding cache**：大表分片放在 HBM/host/远端内存中，通过 GVA 映射和只读 View 共享，避免每次推理都显式拷贝。
- **KV cache / paged KV**：按 block 池化，prefill 和 decode 通过 View/Lease 交接，TE 只负责必要的跨节点搬运。
- **模型权重共享**：多 worker 共享只读权重视图，通过 lease 管理生命周期，减少重复加载。
- **零拷贝推理 I/O**：输入/输出 buffer 由 MemoryEngine 池化并映射，业务直接把本地虚拟地址交给 TE。
- **Host/device 统一内存池**：统一管理 HBM、DRAM、pinned host 和 file-backed buffer，按 location 和访问策略分配。
- **大对象 file/disk backing**：为超出内存容量的大对象提供 file-backed Segment 和按需映射。
- **多租户隔离与访问权**：通过 View/Lease 表达读/写权限、引用计数和回收时机。
- **obmm/memfabric 类直接访问**：把远端内存映射到本地 GVA，让 CPU/NPU 直接 load/store；这类接口属于 MemoryEngine，不属于 TE。

这些场景共同说明：GVA 是内存能力，不是传输能力。GVA/View/Lease 由 `MemoryEngine` 提供，TE 只接收已经可访问的本地地址。

业务调用路径固定为：

1. 创建 `DataFabric` 并确认 `Available()`；通过它取得 `TransferEngine`，需要分配时再取得 `BufferManager`。
2. 由调用方分配本地缓冲区，并通过 `DataFabric::RegisterLocalBuffer` 或 `DataFabric::RegisterLocalMemory` 注册；独立部署可以先用同一个 `DataFabric` 下的 `BufferManager` 分配 `LocalBuffer`。
3. 通过 `DataFabric::OpenSegment` 打开目标 Segment。
4. 简单路径直接调用 `TransferSync`；需要保留在途操作或做流水线时，调用 `TransferAsync` 得到 `TransferHandle`。
5. 用 `Wait` 等待或轮询：`-1` 无限等待，`0` 立即返回快照，`>0` 有界等待。
6. 任务全部进入终态后释放 handle、注销内存、关闭 Segment。

公开 API 只出现 `DataFabric`、`Segment`、`TransferEngine`、`BufferManager` 及其值类型。Transport 由 `DataFabric` 内部装配；对象键、版本、布局、pin 凭证和 Worker 内部地址留在 DataSystem/worker adapter 中。

`transportHint` 是唯一的可选路径提示，默认值为 `UNSPEC`。它只影响首次选路，不改变请求语义；DataSystem 正常调用不应依赖它。

`TransferSync` 是默认入口：调用方只给一组 `Request`，引擎内部完成 handle 创建、提交、等待和回收。只有需要同时保留多个异步操作或做流水线时，才需要显式使用 `TransferHandle` 和 `TransferAsync`。

`TransferResult` 是一次传输操作在某个时刻的完整快照。内部可以把一次操作拆成多个 chunk 执行，这些都属于实现细节。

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

Status st = fabric.RegisterLocalMemory(dst_addr, bytes);
if (!st.IsOk()) {
    return st;
}

SegmentID target = 0;
st = fabric.OpenSegment(&target, segmentName);
if (!st.IsOk()) {
    fabric.UnregisterLocalMemory(dst_addr, bytes);
    return st;
}

Request request{};
request.opcode = Request::OpCode::kRead;
request.source = dst_addr;
request.targetId = target;
request.targetOffset = src_offset;
request.length = bytes;
request.priority = Priority::kHigh;
request.transportHint = TransportType::kUnspec;  // 引擎选路

TransferResult result = engine.TransferSync({ request }, /*timeoutMs=*/1000);
if (!result.callStatus.IsOk()) {
    // 超时等调用级错误在 callStatus 中；result 仍包含逐任务状态。
    // 在确认没有 PENDING task 之前，不能复用 dst_addr。
}

for (const auto &task : result.tasks) {
    if (task.state != TransferState::kCompleted) {
        // 处理单任务失败、超时或取消。
    }
}

fabric.CloseSegment(target);
fabric.UnregisterLocalMemory(dst_addr, bytes);
```

### 2.2 C++：独立部署使用 BufferManager

独立部署时，由 `BufferManager` 分配适合传输的 `LocalBuffer`，再通过 `DataFabric` 注册：

```cpp
DataFabric fabric;
TransferEngine &engine = fabric.Transfer();
BufferManager &buffers = fabric.Buffers();

BufferOptions options;
options.location = "cpu:0";
options.transportType = TransportType::kUnspec;  // 由 BufferManager 选择可用后端

LocalBuffer buffer;
Status st = buffers.Allocate(bytes, options, &buffer);
if (!st.IsOk()) {
    return st;
}

st = fabric.RegisterLocalBuffer(buffer);
if (!st.IsOk()) {
    buffers.Free(&buffer);
    return st;
}

// Request::source 使用 buffer.Data()；传输结束后先注销，再释放 buffer。
fabric.UnregisterLocalBuffer(buffer);
buffers.Free(&buffer);
```

`BufferManager` 由 `DataFabric` 创建；embedded 模式直接注册 worker 已有 buffer，不需要 `BufferManager`。

### 2.3 C++：异步路径 TransferAsync + TransferHandle

需要保留多个在途操作或做流水线时，才显式管理 handle：

```cpp
TransferHandle handle;
Status st = engine.TransferAsync({ request }, &handle);
if (!st.IsOk()) {
    return st;
}

TransferResult result = engine.Wait(handle, /*timeoutMs=*/1000);
if (!result.callStatus.IsOk()) {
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
    Status st = fabric_.OpenSegment(&segment, range.segmentName);
    if (!st.IsOk()) {
        return st;
    }

    Request request{};
    request.opcode = Request::OpCode::kRead;
    request.source = dst;
    request.targetId = segment;
    request.targetOffset = range.offset;
    request.length = range.length;
    request.deadlineNs = range.deadlineNs;

    TransferResult result = engine_.TransferSync({ request }, range.timeoutMs);
    if (!result.callStatus.IsOk()) {
        return result.callStatus;
    }
    if (result.overall.state != TransferState::kCompleted) {
        return Status(K_RUNTIME_ERROR, "transfer task did not complete");
    }
    fabric_.CloseSegment(segment);
    return Status::OK();
}
```

这段代码体现了边界：对象键、版本、副本选择、pin/unpin 和 Segment 刷新都在 DataSystem；TE 不感知对象语义，也不启动第二套对象目录。

### 2.5 Python

```python
from yr.datasystem import (
    DataFabric, TransferEngine, Request, RequestOpcode,
    TransportType, Priority, TransferState, TransferError,
    BufferManager, BufferOptions,
)

fabric = DataFabric()
if not fabric.available():
    raise RuntimeError("data fabric unavailable")
engine = fabric.transfer()

fabric.register_local_memory(dst_addr, size)
segment = fabric.open_segment("10.0.0.2:22000")

request = Request(
    opcode=RequestOpcode.READ,
    source=dst_addr,
    targetId=segment,
    targetOffset=src_offset,
    length=size,
    priority=Priority.HIGH,
    transportHint=TransportType.UNSPEC,
)

result = engine.transfer_sync([request], timeoutMs=1000)
if not result.callStatus.is_ok():
    # 超时等调用级错误在 callStatus 中；result 仍包含逐任务状态。
    pass

for task in result.tasks:
    if task.state != TransferState.COMPLETED:
        print(task.state, task.transferredBytes)

fabric.close_segment(segment)
fabric.unregister_local_memory(dst_addr, size)
```

独立部署也可以使用 `BufferManager` 分配并以 `LocalBuffer` 注册：

```python
buffers = fabric.buffers()
buffer = buffers.allocate(size, BufferOptions(location="cpu:0"))
fabric.register_local_buffer(buffer)

# 传输完成后先注销，再释放 buffer。
fabric.unregister_local_buffer(buffer)
buffers.free(buffer)
```

需要异步提交时，使用 `transfer_async` + `wait`；不需要管理内部切片或额外句柄。

```python
handle = engine.transfer_async([request])
result = engine.wait(handle, timeoutMs=1000)
```

### 2.6 C++ / Python：文件 Segment 与远端 SSD 到 HBM

磁盘/文件资源在接口里有两个层次，不要混用：

- `LocalBufferKind::kDisk`：本地由 `BufferManager` 分配的 disk-backed buffer，例如临时落盘、file-backed mmap 或 NVMe staging。
- `SegmentKind::kFile`：远端文件资源域，文件可以位于 SSD/NVMe；URI 使用 `file://host/path`。`SegmentKind::kDisk` 预留给裸块设备或磁盘区间，不在本示例使用。

下面的 C++ 示例把远端 SSD 上的文件直接读入 HBM。P0 只冻结表达方式，不承诺 GDS/UCX/厂商直通的数据面实现。

```cpp
#include "datasystem/transfer/data_fabric.h"

using namespace datasystem::transfer;
using datasystem::K_RUNTIME_ERROR;
using datasystem::Status;

DataFabricConfig cfg;
cfg.segment.localSegmentName = "10.0.0.2:22000";
DataFabric fabric(cfg);
if (!fabric.Available()) {
    return Status(K_RUNTIME_ERROR, "data fabric unavailable");
}

BufferManager &buffers = fabric.Buffers();
TransferEngine &engine = fabric.Transfer();

// 目标缓冲区在 HBM。LocalBufferKind 描述的是本地 buffer 的资源类型。
BufferOptions hbmOptions;
hbmOptions.kind = LocalBufferKind::kDeviceMemory;
hbmOptions.location = "npu:0";

LocalBuffer dst;
Status st = buffers.Allocate(bytes, hbmOptions, &dst);
if (!st.IsOk()) {
    return st;
}
st = fabric.RegisterLocalBuffer(dst);
if (!st.IsOk()) {
    buffers.Free(&dst);
    return st;
}

// 文件 Segment：DataFabric 只按 scheme 分派给 file resolver；
// host/path 由 file resolver 自己解析。
SegmentID fileSegment = 0;
st = fabric.OpenSegment(&fileSegment,
                        "file://192.168.100.1/path/to/detailed/files");
if (!st.IsOk()) {
    fabric.UnregisterLocalBuffer(dst);
    buffers.Free(&dst);
    return st;
}

SegmentInfo info;
st = fabric.GetSegmentInfo(fileSegment, &info);
if (!st.IsOk()) {
    fabric.CloseSegment(fileSegment);
    fabric.UnregisterLocalBuffer(dst);
    buffers.Free(&dst);
    return st;
}
// info.kind == SegmentKind::kFile 表示远端文件资源域。
// 文件可以位于 SSD；URI 不把介质类型写进 scheme。

Request request{};
request.opcode = Request::OpCode::kRead;
request.source = dst.Data();
request.targetId = fileSegment;
request.targetOffset = fileOffset;
request.length = bytes;
request.transportHint = TransportType::kUnspec;  // 由 TE 选择 GDS/UCX/厂商直通

TransferResult result = engine.TransferSync({ request }, 5000);
// result.callStatus 是调用级结果；result.overall/tasks 是数据面结果。

fabric.CloseSegment(fileSegment);
fabric.UnregisterLocalBuffer(dst);
buffers.Free(&dst);
```

本地 disk-backed buffer 使用同一套 `BufferManager` 接口，只是 `kind` 不同：

```cpp
BufferOptions localDiskOptions;
localDiskOptions.kind = LocalBufferKind::kDisk;
localDiskOptions.location = "nvme0";  // 具体语法由 BufferAllocator 决定

LocalBuffer localDisk;
st = buffers.Allocate(bytes, localDiskOptions, &localDisk);
// 注册后可像 host/device buffer 一样作为 Request::source 使用。
```

Python 表达方式相同：

```python
from yr.datasystem import (
    LocalBufferKind, BufferOptions, DataFabric, Request,
    RequestOpcode, SegmentKind, TransportType,
)

fabric = DataFabric()
engine = fabric.transfer()
buffers = fabric.buffers()

hbm = buffers.allocate(
    size,
    BufferOptions(kind=LocalBufferKind.DEVICE_MEMORY, location="npu:0"),
)
fabric.register_local_buffer(hbm)

file_segment = fabric.open_segment(
    "file://192.168.100.1/path/to/detailed/files"
)
info = fabric.get_segment_info(file_segment)
# info.kind == SegmentKind.FILE 表示远端文件资源域。

request = Request(
    opcode=RequestOpcode.READ,
    source=hbm.data(),
    targetId=file_segment,
    targetOffset=fileOffset,
    length=size,
    transportHint=TransportType.UNSPEC,
)
result = engine.transfer_sync([request], timeoutMs=5000)

fabric.close_segment(file_segment)
fabric.unregister_local_buffer(hbm)
buffers.free(hbm)
```

关键约定：

- `ip:port` 是 DataFabric peer，由内置 `PeerSegmentResolver` 处理；`file://host/path`、`obs://bucket/key`、`s3://bucket/key` 是存储资源定位，DataFabric 只分派 scheme，`host/path`、`bucket/key`、认证和 endpoint 全部由对应 `StorageResolver` 解析。介质是 SSD 还是其他存储由 Segment 描述符说明，不写进 scheme 前缀。
- `SegmentKind::kFile` 表示文件资源域，`SegmentKind::kDisk` 预留给裸块设备或磁盘区间；两者都不表示本地 buffer 类型。
- 远端 SSD -> HBM 的未来路径可以由 GDS、UCX 或厂商直通 Transport 实现；`transportHint` 只是提示，实际选路以及是否经 host staging 由 TE 内部决定。
- 写入方向对称：`kWrite` 可以把 HBM、host 或本地 disk-backed buffer 写入文件 Segment。
- P0 只冻结文件/磁盘资源的表达方式、生命周期和状态语义；GDS/文件直通数据面属于后续 Transport 接入，不在 P1/P2 的首批范围内。

## 3. 冻结的 C++ API

公开 API 放在 `datasystem::transfer`。C++ 公开函数统一使用大驼峰，公开字段和 API 参数使用小驼峰；Python 方法使用 snake_case，公开字段使用小驼峰。`datasystem::TransferEngine` 作为兼容层继续可用。

```cpp
namespace datasystem::transfer {

using Status = datasystem::Status;
using SegmentID = uint64_t;

class TransferHandle;

struct GetSegmentDescOptions {
    uint64_t timeoutUs = 0;  // 0 表示由 resolver 或 provider 使用默认超时
};

// embedded 模式下由宿主注入的描述符提供者。segmentName 是完整定位串，
// provider 通过宿主已有控制面获取序列化后的 SegmentDesc。
class SegmentDescProvider {
public:
    virtual ~SegmentDescProvider() = default;
    virtual Status GetSegmentDesc(const std::string &segmentName,
                                  std::string *serializedDesc,
                                  const GetSegmentDescOptions &options) = 0;
};

// 存储定位串解析扩展点。只处理 file://、obs://、s3:// 等存储资源；
// ip:port 的 peer 由内置 PeerSegmentResolver 处理，不进入这里。
// StorageResolver 只返回 SegmentDesc，不承担数据搬运。
class StorageResolver {
public:
    virtual ~StorageResolver() = default;
    virtual bool Supports(const std::string &segmentName) const = 0;
    virtual Status Resolve(const std::string &segmentName,
                           std::string *serializedDesc,
                           const GetSegmentDescOptions &options) = 0;
};

struct SegmentConfig {
    std::string localSegmentName;  // p2p 为空时自动生成 ip:port；embedded 模式必填
    std::string rpcAddress;         // 仅 p2p 模式使用
    uint16_t rpcPort = 0;           // 仅 p2p 模式使用
    // 非空时进入 embedded 模式：不启动内置控制面 RPC。
    std::shared_ptr<SegmentDescProvider> segmentDescProvider;
};

struct EngineConfig {
    std::string deviceName;
};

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

enum class Priority : uint8_t {
    kHigh = 0,
    kMedium = 1,
    kLow = 2,
};

enum class LocalBufferKind : int {
    kHostMemory = 0,
    kDeviceMemory = 1,
    kFile = 2,
    kDisk = 3,
};

enum class SegmentKind : int {
    kMemory = 0,  // peer 内存资源
    kFile = 1,    // 文件资源，例如 file://host/path
    kObject = 2,  // OBS/S3 等对象资源
    kDisk = 3,    // 裸块设备或磁盘区间
};

struct BufferOptions {
    LocalBufferKind kind = LocalBufferKind::kHostMemory;
    std::string location = "*";
    int32_t numaNode = -1;  // -1 表示由 BufferAllocator 选择；>= 0 指定 NUMA 节点
    TransportType transportType = TransportType::kUnspec;
    std::string shmPath;
    size_t shmOffset = 0;
    bool internal = false;
    uint64_t globalAddress = 0;
};

struct SegmentInfo {
    struct Buffer {
        uint64_t base = 0;
        uint64_t length = 0;
        LocalBufferKind kind = LocalBufferKind::kHostMemory;
        std::string location;
        int32_t numaNode = -1;
    };

    SegmentKind kind = SegmentKind::kMemory;
    std::vector<Buffer> buffers;
};

struct Request {
    enum class OpCode { kRead, kWrite };

    OpCode opcode = OpCode::kRead;
    void *source = nullptr;          // 本地已注册地址
    SegmentID targetId = 0;          // DataFabric::OpenSegment 返回
    uint64_t targetOffset = 0;       // 目标 Segment 内偏移
    size_t length = 0;               // 传输字节数
    Priority priority = Priority::kHigh;
    TransportType transportHint = TransportType::kUnspec;
    uint64_t deadlineNs = 0;         // 绝对单调时钟；0 表示不设置请求级截止时间
    std::string policyName;          // 预留策略名；P0 可为空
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
    size_t transferredBytes = 0;
    Status error;
};

struct TransferResult {
    Status callStatus;
    TransferTaskStatus overall;
    std::vector<TransferTaskStatus> tasks;  // 顺序与 requests 一致
};

// 独立部署时由 BufferManager 返回的 move-only 非 owning 句柄；embedded 模式可不使用。
// 资源所有权在 BufferManager，析构只使句柄失效，必须显式 Free。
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
    LocalBufferKind Kind() const;
    std::string Location() const;
    int32_t NumaNode() const;
    const BufferOptions &Options() const;
};

// 资源层：只负责分配和释放，不负责传输、映射或 Segment 语义。
class BufferManager {
    friend class DataFabric;
public:
    ~BufferManager();

    BufferManager(const BufferManager &) = delete;
    BufferManager &operator=(const BufferManager &) = delete;

    Status Allocate(size_t size, const BufferOptions &options,
                    LocalBuffer *buffer);
    Status Free(LocalBuffer *buffer);

private:
    BufferManager();
};

class TransferEngine {
    friend class DataFabric;
public:
    ~TransferEngine();

    TransferEngine(const TransferEngine &) = delete;
    TransferEngine &operator=(const TransferEngine &) = delete;

    bool Available() const;

    // 结果型 API：直接返回 TransferResult，调用级错误在 result.callStatus 中。
    TransferResult TransferSync(const std::vector<Request> &requests,
                                int64_t timeoutMs = -1);

    // 控制型 API：只表示请求是否被受理；K_OK 不代表数据已经传完。
    Status TransferAsync(const std::vector<Request> &requests,
                         TransferHandle *handle);

    Status CancelTransfer(const TransferHandle &handle, size_t taskId);
    TransferResult Wait(const TransferHandle &handle,
                        int64_t timeoutMs = -1);

private:
    TransferEngine();
    explicit TransferEngine(const std::string &configPath);
    explicit TransferEngine(const EngineConfig &config);
};

struct DataFabricConfig {
    SegmentConfig segment;
    EngineConfig engine;
};

// 唯一的 composition root：创建并持有内部 Segment 实现、TransferEngine 和 BufferManager；
// 后续 MemoryEngine 也挂在这里，但 P0 不暴露其接口。组件之间默认依赖具体内部类，
// 只有扩展点使用接口。
class DataFabric {
public:
    DataFabric();
    explicit DataFabric(const std::string &configPath);
    explicit DataFabric(const DataFabricConfig &config);
    ~DataFabric();

    DataFabric(const DataFabric &) = delete;
    DataFabric &operator=(const DataFabric &) = delete;

    bool Available() const;
    std::string GetLocalSegmentName() const;
    std::string GetControlAddress() const;
    uint16_t GetControlPort() const;

    Status OpenSegment(SegmentID *handle, const std::string &segmentName);
    Status CloseSegment(SegmentID handle);
    Status GetSegmentInfo(SegmentID handle, SegmentInfo *info);

    Status RegisterLocalBuffer(const LocalBuffer &buffer);
    Status UnregisterLocalBuffer(const LocalBuffer &buffer);
    Status RegisterLocalMemory(void *addr, size_t size);
    Status UnregisterLocalMemory(void *addr, size_t size = 0);
    Status RegisterLocalMemory(const std::vector<void *> &addrs,
                               const std::vector<size_t> &sizes);
    Status UnregisterLocalMemory(const std::vector<void *> &addrs,
                                 const std::vector<size_t> &sizes = {});

    TransferEngine &Transfer();
    BufferManager &Buffers();
};

}  // namespace datasystem::transfer
```

约定：

- `TransferSync` 是默认入口：内部创建 handle、提交、等待和回收，调用方不需要感知 handle 生命周期。
- `TransferAsync` 只在请求被受理后返回 handle；`Status::IsOk()` 只表示受理成功，不表示传输完成。调用方用 handle 查询、等待或取消。
- `Wait` 是唯一的结果查询/等待入口：`timeoutMs == -1` 无限等待，`0` 立即返回当前快照，`>0` 表示调用级等待上限。
- `Wait` 直接返回 `TransferResult`，调用级错误在 `result.callStatus` 中。
- `TransferSync` 没有返回 handle，因此 `timeoutMs == 0` 不适用，返回 `K_INVALID`；`-1` 表示无限等待，`>0` 表示有界等待并保证返回前排空。
- 控制面模式由配置隐式选择：未注入 `segmentDescProvider` 时为 `p2p`；注入后为 `embedded`。`embedded` 模式下 `rpcAddress` 必须为空且 `rpcPort == 0`，`p2p` 模式下 `segmentDescProvider` 必须为空；混用返回 `K_INVALID`。
- `ip:port` 是 peer 的规范定位串，由内置 `PeerSegmentResolver` 通过 DataFabric 控制面获取描述符。
- `file://`、`obs://`、`s3://` 是存储资源定位串，由对应 `StorageResolver` 解析 scheme 之后的全部内容；DataFabric 核心不解析 host、path、bucket 或 key。
- `segmentDescProvider != nullptr` 时进入 `embedded` 模式：`DataFabric::OpenSegment` 通过 provider 获取序列化后的 `SegmentDesc`，并由 `DataFabric` 内部解码和导入；`DataFabric` 不启动内置控制面 RPC。
- `DataFabric::OpenSegment`/`CloseSegment`/`GetSegmentInfo` 是 Segment 的唯一公开入口；`TransferEngine` 不暴露 Segment 管理接口。
- `TransferEngine` 不暴露 GVA 映射接口。需要 GVA/View/Lease 时，由后续 `MemoryEngine` 提供，再把得到的本地地址交给 TE。
- `ExportLocalSegmentDesc` 是控制面 adapter 接口，用于生成本端序列化后的 `SegmentDesc`；网络传输由 p2p 控制面服务或宿主 adapter 负责。
- `TransferHandle` 是 move-only 的 RAII 句柄，公开 API 不提供单独的 handle 释放函数。销毁一个已经进入终态的 handle 只释放本地引用；仍有 `PENDING` task 时销毁 handle 不会隐式取消，引擎会保留 handle 的内部状态直到终态。

### 3.1 控制面 adapter API（非业务 API）

`ExportLocalSegmentDesc` 供控制面 adapter 使用。p2p 模式的内置控制面 RPC server 和 embedded 模式的宿主 RPC adapter 都调用同一个函数；它不是业务 API：

```cpp
// datasystem/transfer/control_plane.h
namespace datasystem::transfer {

// 序列化当前本地 SegmentDesc，不发起网络请求。
Status ExportLocalSegmentDesc(const DataFabric &fabric,
                              std::string *serializedDesc);

}  // namespace datasystem::transfer
```

序列化格式、版本兼容和控制面错误映射见 `segment/详细设计.md`。这段逻辑属于 Segment，不属于 TransferEngine；TE 只消费已经解析并注册好的 Segment。

## 4. 冻结的 Python API

Python 名称沿用 TENT pybind 的风格。C++ 的 `TransferSync`/`TransferAsync` 对应 `transfer_sync`/`transfer_async`。Python 同样只暴露 `TransferHandle` 和 `TransferResult`；`transfer_async` 返回一个 `TransferHandle`，由 Python 对象生命周期管理。

`embedded` 是 C++ 嵌入模式；Python 只使用 `p2p` 模式，不要求实现 `StorageResolver` 或 `SegmentDescProvider`。Python 的 `open_segment("ip:port")` 走 peer resolver，`open_segment("file://...")`、`open_segment("obs://...")`、`open_segment("s3://...")` 走 storage resolver。

```python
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


class Priority(IntEnum):
    HIGH = 0
    MEDIUM = 1
    LOW = 2


class RequestOpcode(Enum):
    READ = 0
    WRITE = 1


class LocalBufferKind(Enum):
    HOST_MEMORY = 0
    DEVICE_MEMORY = 1
    FILE = 2
    DISK = 3


@dataclass(frozen=True)
class Request:
    opcode: RequestOpcode
    source: int
    targetId: SegmentID
    targetOffset: int
    length: int
    priority: Priority = Priority.HIGH
    transportHint: TransportType = TransportType.UNSPEC
    deadlineNs: int = 0
    policyName: Optional[str] = None


class LocalBuffer:
    def valid(self) -> bool: ...
    def data(self) -> int: ...
    def size(self) -> int: ...
    def location(self) -> str: ...
    def numa_node(self) -> int: ...
    def kind(self) -> LocalBufferKind: ...


class BufferManager:
    def allocate(self, size: int,
                 options: Optional[BufferOptions] = None) -> LocalBuffer: ...
    def free(self, buffer: LocalBuffer) -> None: ...


class DataFabric:
    def __init__(self, configPath: Optional[str] = None,
                 config: Optional[DataFabricConfig] = None): ...
    def available(self) -> bool: ...
    def local_segment_name(self) -> str: ...
    def control_address(self) -> str: ...
    def control_port(self) -> int: ...
    def open_segment(self, segmentName: str) -> SegmentID: ...
    def close_segment(self, handle: SegmentID) -> None: ...
    def get_segment_info(self, handle: SegmentID) -> SegmentInfo: ...
    def register_local_buffer(self, buffer: LocalBuffer) -> None: ...
    def unregister_local_buffer(self, buffer: LocalBuffer) -> None: ...
    def register_local_memory(self, addr: int, size: int) -> None: ...
    def unregister_local_memory(self, addr: int, size: int = 0) -> None: ...
    def transfer(self) -> TransferEngine: ...
    def buffers(self) -> BufferManager: ...


class TransferEngine:
    def available(self) -> bool: ...

    def transfer_sync(self, requests: Sequence[Request],
                      timeoutMs: int = -1) -> TransferResult: ...
    def transfer_async(self, requests: Sequence[Request]) -> TransferHandle: ...
    def cancel_transfer(self, handle: TransferHandle, taskId: int) -> None: ...

    def wait(self, handle: TransferHandle,
             timeoutMs: int = -1) -> TransferResult: ...
```

Python 分两类接口：

- `transfer_async`、`cancel_transfer` 等控制操作失败时抛 `TransferError`；`transfer_async` 成功只表示请求被受理，不表示传输完成。
- `transfer_sync`、`wait` 直接返回 `TransferResult`；超时等调用级错误在 `result.callStatus` 中，不抛异常。逐任务状态在 `result.tasks` 中。
- `wait(handle, -1)` 无限等待，`wait(handle, 0)` 立即返回当前快照，`wait(handle, timeoutMs > 0)` 有界等待。

`TransferResult.callStatus` 是 Python 的 `Status` 对象，可直接调用 `is_ok()`、`is_error()` 和 `to_string()`。

## 5. 行为契约

### 5.1 生命周期

- `DataFabric` 构造完成后，只有 `Available() == true` 才能取得 `TransferEngine`/`BufferManager` 并使用。
- `DataFabric` 析构会释放内部 Segment 实现、Transport 和 `BufferAllocator`；通过 `Transfer()`/`Buffers()` 取得的引用只在 `DataFabric` 生命周期内有效。调用方仍应先完成 `TransferHandle`、Segment 和 buffer 的显式释放。
- `DataFabric::OpenSegment` 对同一名称返回稳定句柄；`DataFabric::CloseSegment` 后该句柄失效。
- 仍有 `TransferHandle` 引用某个 Segment 时，`CloseSegment` 返回 `K_NOT_READY`；handle 仍有 `PENDING` task 时，引擎延迟回收其内部状态。
- `embedded` 模式的远端描述符由 `SegmentDescProvider` 获取，`DataFabric::OpenSegment` 内部完成解码和导入。控制面 adapter 使用 `ExportLocalSegmentDesc` 生成本端序列化后的 `SegmentDesc`；业务 API 不暴露导出/导入函数。

### 5.2 本地内存

- `TransferEngine` 既不分配也不注册业务 buffer；本地 buffer 由调用方或宿主 worker 负责分配和释放，注册关系由 `DataFabric::RegisterLocalBuffer`/`RegisterLocalMemory` 维护。
- 独立部署可通过 `fabric.Buffers()` 获得 `BufferManager`，再用 `Allocate` 获得 `LocalBuffer`；`embedded` 模式可以直接注册 worker 已有的 raw buffer，不要求使用 `BufferManager`。
- `LocalBuffer` 是 move-only 的非 owning 句柄，资源所有权在 `BufferManager`；析构只使句柄失效，不释放资源。注册到本地 Segment 后仍由原持有者负责生命周期，必须先注销再 `Free`。
- `LocalBuffer` 绑定创建它的 `DataFabric`；把 A fabric 创建的 `LocalBuffer` 注册到 B fabric 返回 `K_INVALID`。
- `BufferOptions` 在分配阶段使用 `kind`、`location`、`numaNode`、`transportType` 和 `globalAddress` 等字段。`LocalBuffer` 会保留这些属性，TE 通过 `LocalBufferRef` 获得资源类型、位置和 NUMA 节点。
- `DataFabric::RegisterLocalBuffer`/`RegisterLocalMemory` 成功后，`LocalBufferRegistry` 会协调 `TransportRegistry` 完成 Transport 侧 pin/register，之后才能提交引用该范围的请求。
- `DataFabric::UnregisterLocalBuffer`/`UnregisterLocalMemory` 前必须确认相关 task 已进入终态；无法确认时返回 `K_NOT_READY`。
- 同一范围重复注册、重叠注册或长度不一致属于 `K_INVALID`。`size == 0` 的注销表示注销该地址对应的完整已注册范围。
- GVA 映射、View 和 Lease 不属于 TE；后续由 `MemoryEngine` 提供。TE 只接收已经可访问的本地地址。
- TE 内部如果需要 staging/scratch buffer，由 TE 自己的 Transport 层管理，不暴露为业务 API，也不经过 `BufferManager`。

### 5.3 Request 语义

- `kRead`：从 `<targetId, targetOffset>` 读取 `length` 字节到本地 `source`。
- `kWrite`：从本地 `source` 写入 `<targetId, targetOffset>` 指向的远端范围。
- `source` 是本地可访问的虚拟地址，必须已通过 `DataFabric::RegisterLocalBuffer` 或 `RegisterLocalMemory` 注册；如果它来自 GVA/View，应先由 `MemoryEngine` 映射得到。`targetId` 必须由 `DataFabric::OpenSegment` 获得。
- `length == 0`、空 `source`、越界范围或非法 `targetId` 返回 `K_INVALID`。
- `transportHint == kUnspec` 时由 TransferEngine 选路；非 `kUnspec` 只固定首次尝试，失败后的重选仍由 TransferEngine 负责。
- `deadlineNs` 是绝对单调时钟时间戳，`0` 表示不设置请求级截止时间。

### 5.4 状态模型：Status、TransferState、TransferTaskStatus 和 TransferResult

`TransferHandle` 是异步操作句柄，不是数据单位。`TransferSync` 隐藏它；只有 `TransferAsync` 高级路径需要显式持有。

- `TransferSync(requests, timeoutMs)` 内部创建 handle、提交、等待并回收，调用方不需要感知 handle 或内部 chunk。
- `TransferSync` 在实现上就是 `TransferAsync` + `Wait` 的组合，不另设执行路径；额外约束是 `timeoutMs == 0` 非法，以及超时后必须取消并排空才能返回。
- `TransferSync` 没有把 handle 交给调用方，因此它不允许带着 `PENDING` task 返回。即使等待超过 `timeoutMs`，它也应先请求取消并继续等待排空，再返回最终快照；`timeoutMs` 是取消/等待目标，不保证硬超时返回。
- `TransferAsync(requests, &handle)` 只负责受理，不等待数据完成。一个 handle 对应一次提交；空数组返回 `K_INVALID`。
- `TransferHandle` 持有 Segment 和已注册内存的引用。丢弃 handle 不代表取消已经下发的操作，调用方应先用 `Wait` 确认终态，再复用缓冲区。

`TransferResult` 是一次查询或等待的快照，包含三部分：

- `callStatus`：这次 API 调用本身是否成功。它是调用级 `Status`，例如 `K_OK`、`K_INVALID`、`K_RPC_DEADLINE_EXCEEDED`。
- `overall`：所有 task 的聚合状态，类型是 `TransferTaskStatus`。
- `tasks`：每个 `Request` 对应的逐任务状态，类型是 `TransferTaskStatus`。

四个层次不要混用：

| 类型 | 回答的问题 | 出现位置 |
| --- | --- | --- |
| `Status` | 这次 API 调用是否成功？ | 控制型 API 的返回值；`TransferResult.callStatus` |
| `TransferState` | 这个 task 当前走到哪一步？ | `TransferTaskStatus.state` |
| `TransferTaskStatus` | 这个 task 的进度快照是什么？ | `TransferResult.overall`、`TransferResult.tasks[i]` |
| `TransferResult` | 这次传输操作当前的完整快照是什么？ | `TransferSync`、`Wait` 的返回值 |

为什么 `Wait` 直接返回 `TransferResult`：等待的目的就是取得结果，超时也只是“这次等待调用没有在时限内完成”，适合放在 `callStatus`；如果改成 `Status Wait(..., TransferResult*)`，调用方需要同时处理返回码和出参，两个错误通道反而更容易漏判。

为什么 `TransferAsync` 不返回 `TransferResult`：提交成功时还没有任何数据面结果。把 handle 和一堆 `PENDING` 快照塞进 `TransferResult`，会让“受理结果”和“传输结果”混在一起；因此 `TransferAsync` 只返回受理 `Status`，handle 通过出参给出，真正的结果由后续 `Wait` 返回。

`TransferTaskStatus` 只描述数据面进度：

- `state`：`INITIAL`、`PENDING`、`COMPLETED` 等。
- `transferredBytes`：已确认完成传输的字节数下界。
- `error`：task 级错误详情；只有 `INVALID`、`CANCELED`、`TIMEOUT`、`FAILED` 等失败/终止状态才有意义，其他状态为 `K_OK`。它和 `callStatus` 不是一回事。

因此 `callStatus` 和 `overall` 不能混用：查询成功但数据传输失败时，`callStatus == K_OK`，`overall.state == FAILED`。

其他约定：

- `tasks` 的顺序与提交顺序一致，`tasks.size()` 等于已提交请求数。
- `overall` 按严重程度聚合：`FAILED > TIMEOUT > CANCELED > INVALID > PENDING > COMPLETED/INITIAL`。全部任务完成时才是 `COMPLETED`。
- `overall.transferredBytes` 是所有 task 的已确认字节数之和；`overall.error` 取最严重 task 的 `error`，全部正常时为 `K_OK`。

状态定义：

| 状态 | 含义 |
| --- | --- |
| `INITIAL` | 尚未开始 |
| `PENDING` | 引擎仍可能访问该请求的内存 |
| `INVALID` | 参数或范围非法 |
| `CANCELED` | 任务被取消 |
| `COMPLETED` | 数据已交付 |
| `TIMEOUT` | 请求级截止时间已到 |
| `FAILED` | 传输失败，且未进入上述终态 |

只有 `INVALID`、`CANCELED`、`COMPLETED`、`TIMEOUT`、`FAILED` 是终态。`INITIAL` 和 `PENDING` 不是终态；在 `PENDING` 时释放或复用缓冲区是未定义行为。

### 5.5 等待、超时和取消

`Wait(handle, timeoutMs)` 是唯一的结果查询/等待入口，返回 `TransferResult`。`timeoutMs` 的语义统一如下：

| `timeoutMs` | `Wait` 的行为 |
| --- | --- |
| `-1` | 一直等待，直到所有 task 进入终态 |
| `0` | 立即返回当前快照，不等待、不主动取消 |
| `>0` | 最多等待指定毫秒；超时后请求取消未下发 task，并要求在途 task 停止 |

轮询直接使用 `Wait(handle, 0)`，不需要单独的查询接口。

- `Wait(handle, 0)` 的 `callStatus == K_OK` 只表示查询成功；`overall`/`tasks` 仍可能是 `PENDING` 或 `FAILED`。
- `Wait(handle, -1)` 返回时所有 task 都已进入终态；`callStatus == K_OK` 表示等待成功，不表示所有 task 都成功。
- `Wait(handle, >0)` 超时时，`callStatus` 返回 `K_RPC_DEADLINE_EXCEEDED`，`result.overall` 和 `result.tasks` 仍应填充当前可见状态；调用方必须继续用同一个 handle 查询，直到没有 `PENDING` 才能复用缓冲区。
- `TransferSync` 没有返回 handle，因此不能把“超时”直接等同于“可以复用缓冲区”。实现必须先完成取消/排空再返回；这是 P1 后端必须满足的 quiescence 契约。
- `TransferSync` 的 `timeoutMs == 0` 不适用，返回 `K_INVALID`；它只接受 `-1` 或 `>0`。
- `CancelTransfer` 是尽力而为且幂等；返回 `K_OK` 只表示取消请求已受理，不表示任务已进入终态。

### 5.6 错误模型

C++ 的返回类型由“这个 API 是否能直接给出传输结果”决定，而不是所有函数都返回 `Status`：

| API | 返回类型 | 含义 |
| --- | --- | --- |
| `TransferSync` | `TransferResult` | 等待到终态后返回调用状态和逐任务结果 |
| `TransferAsync` | `Status` + 出参 `TransferHandle` | 只表示是否受理；此时还没有传输结果 |
| `Wait` | `TransferResult` | 唯一查询/等待入口；超时策略由 `timeoutMs` 决定 |
| `CancelTransfer` | `Status` | 只表示取消请求是否受理 |
| Segment/内存操作 | `Status` | 纯控制操作，成功时没有传输结果负载 |

`Status` 错误码至少覆盖：

| 错误码 | 使用场景 |
| --- | --- |
| `K_INVALID` | 参数、范围或生命周期非法 |
| `K_NOT_READY` | 仍有 PENDING task，暂不能释放/注销 |
| `K_NOT_SUPPORTED` | 当前后端不支持该操作 |
| `K_RPC_DEADLINE_EXCEEDED` | `TransferSync`/`Wait` 的 `callStatus` 超时 |
| `K_RUNTIME_ERROR` | 引擎内部错误 |
| `K_RDMA_ERROR` | RDMA/UCX 数据面错误 |

逐任务失败不使 `callStatus` 变成失败；它体现在 `TransferResult.overall`、`TransferResult.tasks[i].state` 和 `TransferResult.tasks[i].error` 中。只有查询/等待本身失败、超时或引擎不可用才使 `callStatus` 非 `K_OK`。`Status` 是调用级错误对象，`TransferState` 是数据面生命周期枚举，两者不是同一层概念。

Python 的 `transfer_sync`、`wait` 返回 `TransferResult`；`transfer_async`、`cancel_transfer` 失败时抛 `TransferError`。

### 5.7 并发约束

- `DataFabric` 的 Segment 操作、buffer 注册和 `TransferEngine` 的 handle 管理调用可以跨线程并发。
- 同一个 `TransferHandle` 的 `CancelTransfer`、`Wait` 不允许并发调用。
- `DataFabric::RegisterLocalBuffer`/`RegisterLocalMemory`、`DataFabric::UnregisterLocalBuffer`/`UnregisterLocalMemory`、`DataFabric::OpenSegment`、`DataFabric::CloseSegment` 与引用同一资源的在途任务之间存在生命周期约束，不能绕过状态检查并发释放。

## 6. 与 DataSystem 的接入边界

| 能力 | DataSystem | DataFabric |
| --- | --- | --- |
| 对象键、版本、布局 | 负责 | 不感知 |
| 对象范围 pin/unpin | 负责 | 只保证请求期间不释放已注册 buffer |
| 业务 buffer 分配与释放 | 负责；独立部署可由 `BufferManager` 承担 | 不负责，只注册/注销已有 buffer |
| 副本选择、对象目录 | 负责 | 不负责 |
| Segment 名称、刷新和失效处理 | 负责对象语义和名称生成 | 内部 Segment 实现按 `segmentName` 打开/关闭并维护描述符 |
| peer 解析（`ip:port`） | 不负责 | 内置 `PeerSegmentResolver` 通过 DataFabric 控制面获取描述符 |
| 存储定位串解析（file/obs/s3） | 不负责 | 对应 `StorageResolver` 解析 scheme 之后的全部内容 |
| Segment 描述符传输 | 负责（复用 worker RPC） | `SegmentDescProvider` 负责 peer 描述符；`StorageResolver` 负责存储资源描述符 |
| 控制面 RPC server | 负责启动、鉴权、生命周期 | `embedded` 模式下 `DataFabric` 不启动 |
| GVA/View/Lease | 不感知 | 由后续 `MemoryEngine` 提供，TE 不提供 |
| 传输路径、切片、重试、选路 | 不负责 | `TransferEngine` 负责 |
| TCP/UB fallback | 负责 | P0/P1/P2 不改变 |
| TransferHandle 生命周期 | 适配器负责 | `TransferEngine` 提供 API 和状态 |

推荐接入方式：

1. DataSystem 适配器把对象位置转换成 `SegmentID + targetOffset`。
2. 对象版本、pin、副本选择和对象失效仍留在 DataSystem。
3. P1 把 Ascend/HIXL 作为 TransferEngine 内部 Transport 接入；DataSystem 不包含 HIXL 头文件。
4. P2 把 UCX/RDMA 作为另一个内部 Transport 接入；同一份 `Request` 和 `TransferResult` 不变。
5. 先选择一个读路径做灰度，不影响 TCP/UB 路径；验证后再扩展到批量读写。
6. DataSystem 在 worker 内创建 `DataFabric`，使用 `embedded` 模式复用已有的控制面和 Segment 命名，不启动第二套 Segment 控制面 RPC。
7. worker adapter 实现 `SegmentDescProvider`，用现有 worker RPC 拉取描述符；worker RPC handler 调用 `ExportLocalSegmentDesc` 提供本地描述符。DataFabric 不 include worker/brpc/protobuf 头文件。

## 7. 当前设计还差什么

P0 不是“只画一个接口”，还需要补齐以下基础件：

1. **统一状态类型**：公开 API 使用 `datasystem::Status`/`StatusCode`；子项目内部的 `Result`/`ErrorCode` 提供一一映射。`Wait` 超时需要稳定的超时错误码；当前暂用 `K_RPC_DEADLINE_EXCEEDED`，P0 实现前应确认是否新增更准确的 transfer timeout 码。
2. **公共头文件**：新增 `datasystem::transfer` 的 `data_fabric.h`、`segment.h`、`storage_resolver.h`、`control_plane.h`、`transfer_engine.h`、`buffer_manager.h`、`types.h`、`status.h`，并保证 `datasystem::TransferEngine` 兼容层头文件不被污染。`SegmentService`、`SegmentResolver`、`SegmentRegistry` 和 `LocalBufferRegistry` 只存在于实现内部，不作为公开头文件暴露。
3. **Python 绑定**：确定模块路径、异常层级、`TransferResult` 的构造和 `TransferError.status` 的映射；C++ 重载在 Python 中拆成固定名字，不能靠返回类型分派。
4. **Segment 适配层**：DataSystem 的 worker/对象位置如何映射成稳定的 `segmentName`，以及 Segment 失效后如何重新打开，需要单独定义。`ip:port` 表示 DataFabric peer，走 `PeerSegmentResolver`；`file://`、`obs://`、`s3://` 表示存储资源，scheme 之后的全部内容由 `StorageResolver` 解析。DataFabric 只做定位串分类，不拆分存储路径。`embedded` 模式还要定义 `SegmentDescProvider` 的 `timeoutUs`、错误映射、缓存/刷新和 worker RPC 方法。
5. **TransferHandle 状态机骨架**：即使 P0 不接数据面，也要有 handle 生命周期、task 下标、状态聚合、超时和取消的空实现/回环实现，保证 P1 接 HIXL 时公开语义不变。特别是 `TransferSync` 的“超时后仍需排空”语义要有可验证的回环实现。
6. **兼容层**：`Initialize`、`RegisterMemory`、`TransferSyncRead`、`BatchTransferSyncRead` 继续可用；兼容层与公开 API 共用同一套注册表和连接缓存。
7. **BufferManager 与扩展点边界**：定义 host/device/file/disk `BufferAllocator` 的选择和错误码，明确内部具体类 `BufferAllocatorRegistry`、`SegmentResolver`、`SegmentRegistry`、`LocalBufferRegistry`、`TransportRegistry` 与扩展点 `StorageResolver`、`SegmentDescProvider`、`BufferAllocator`、`Transport` 的边界。P0 至少提供 host 内存回环实现，P1 再接 HIXL/NPU。必须验证 `Allocate -> Register -> Unregister -> Free` 的顺序，以及 `LocalBuffer` 先于 `BufferManager` 析构的场景。
8. **MemoryEngine 场景验证**：EmbeddingTable、KV cache、模型权重共享、零拷贝 I/O、file-backed 大对象和多租户 View/Lease 需要分别定义最小生命周期；P0 只冻结场景和依赖方向，不冻结接口。
9. **测试矩阵**：P0 至少覆盖参数校验、`BufferManager`/`LocalBuffer` 生命周期、TransferHandle 生命周期、状态聚合、超时结果、Python 异常映射和 DataSystem 适配器的编译级用例。

## 8. 已冻结的决策

以下内容在本版中视为 P0 约定，后续修改需要显式升级 API 版本：

1. 公开模型采用 TENT 风格：`Request`、异步提交、`Wait` 查询；Transport 由 DataFabric 内部装配，不作为公开安装接口。
2. 公开 API 只暴露 `DataFabric`、`Segment`、`TransferEngine`、`BufferManager` 及其值类型；Transport 由 `DataFabric` 内部装配。
3. 结果对象统一叫 `TransferResult`。
4. 同步入口叫 `TransferSync`，异步提交入口叫 `TransferAsync`；Python 对应 `transfer_sync`/`transfer_async`。
5. `Wait(handle, timeoutMs)` 是唯一的结果查询/等待入口，直接返回 `TransferResult`，不使用 `TransferResult*` 出参。
6. C++/Python 的结果型 API 都返回同一个 `TransferResult`，不按参数拆成多种返回形状。
7. `Wait` 超时是调用级错误，放在 `result.callStatus`；`result.overall`/`result.tasks` 尽可能填充当前快照。调用方必须确认没有 `PENDING` 后复用缓冲区。
8. `TransferAsync` 返回 `Status` 只表示受理；`K_OK` 不代表传输完成。
9. 公开层只出现 `TransferHandle` 和 `TransferResult`；内部调度切片不进入公开模型。
10. 单 task 状态类型命名为 `TransferTaskStatus`，避免和调用级 `Status` 混淆。
11. C++ 公开函数统一使用大驼峰；公开字段和 API 参数使用小驼峰；Python 方法使用 snake_case，公开字段使用小驼峰。
12. `Segment` 是 `DataFabric` 级共享概念，由 `DataFabric` 管理；TE 不私有持有。`DataFabric::OpenSegment`/`CloseSegment`/`GetSegmentInfo` 是唯一公开入口；`DataFabric` 内部负责远端描述符的解码和导入。
13. C++ 支持 `embedded` 控制面模式：通过 `SegmentConfig::segmentDescProvider` 注入宿主实现；此时 `DataFabric` 不启动内置控制面 RPC，也不 include worker/brpc/protobuf 类型。`ExportLocalSegmentDesc` 是 p2p 与 embedded 共用的控制面 adapter 接口。
14. GVA/View/Lease 属于 `MemoryEngine`；TE 只接收已经可访问的本地地址。
15. P0 不实现数据面；P1 接 Ascend/HIXL；P2 接 UCX/RDMA；TCP、UB 保持现状。GVA/直访的 `MemoryEngine` 不在 P0-P2 实现，它在同一 `DataFabric` 下扩展。
16. peer 控制面只支持 `p2p` 和 `embedded` 两种模式。
17. `DataFabric` 是唯一 composition root；`DataFabric::Transfer()` 和 `DataFabric::Buffers()` 分别返回 `TransferEngine`/`BufferManager`。不引入跨模块共享的 `RuntimeContext` 或 `ResourceRegistry`；组件之间默认依赖具体内部类，只有 `StorageResolver`、`SegmentDescProvider`、`Transport`、`BufferAllocator` 等真正的扩展点使用接口。
18. `BufferManager` 覆盖 host/device/file/disk，位于资源层，是 TE/MemoryEngine 之下的一层；TE 不直接依赖它。`MemoryEngine` 负责池化、GVA/直访、View/Lease，复用内部 Segment 实现和 `BufferManager`。
19. `MemoryEngine` 的首批目标场景是 EmbeddingTable、KV cache、模型权重共享、零拷贝推理 I/O、host/device 统一内存池、file-backed 大对象、多租户 View/Lease 和 obmm/memfabric 类直接访问。
20. 本地 buffer 注册/注销属于 `DataFabric` 的 Segment 管理，不属于 `TransferEngine`。TE 只消费已注册 buffer，不拥有注册关系。
21. `segmentName` 分两类：`ip:port` 表示 DataFabric peer；`file://`、`obs://`、`s3://` 表示存储资源。DataFabric/SegmentService 不解析存储路径；`StorageResolver` 只负责定位串解析，新增存储类型只注册新的 resolver，不修改核心分支。

## 9. P0 验收标准

- 简单业务路径通过 `DataFabric` 取得 `TransferEngine`，使用 `DataFabric::OpenSegment`、`Request`、`TransferResult` 就能表达一次 READ 或 WRITE，不需要感知 handle 或内部 chunk。
- C++ 和 Python 都能表达 `DataFabric` 初始化、取得 TE/BufferManager、本地 buffer 注册、Segment 打开/关闭、`TransferSync`/`TransferAsync`、逐任务状态和整体结果。
- 独立部署可以通过 `fabric.Buffers()` 获取 `BufferManager`，分配 `LocalBuffer` 并通过 `fabric.RegisterLocalBuffer()` 注册；`embedded` 不要求使用 `BufferManager`。
- 公开 API 只包含 `DataFabric`、`Segment`、`TransferEngine`、`BufferManager` 及其值类型；对象键、protobuf 或 Worker 内部地址留在适配层。
- `transportHint` 默认 `kUnspec`，不设置时由 TransferEngine 选路。
- `Wait` 的超时、取消和 `PENDING` 内存安全语义在 C++/Python 中一致。
- `TransferEngine` 公开 API 不包含业务 buffer 分配/释放接口，也不包含 GVA/View/Lease 接口。
- DISK 示例同时覆盖本地 `LocalBufferKind::kDisk` 与远端 `SegmentKind::kFile`（`file://host/path`，文件可位于 SSD），能表达远端 SSD 文件 -> HBM 的 READ；P0 不要求实现文件/GDS 数据面。
- 不存在跨模块的 `RuntimeContext`；各组件内部使用具体类协作，只有 `StorageResolver`、`SegmentDescProvider`、`Transport`、`BufferAllocator` 等扩展点使用接口，不存在 `Ixxx` 泛滥。
- `ip:port` 不进入 `StorageResolverRegistry`，`file://`、`obs://`、`s3://` 不进入 `PeerSegmentResolver`；DataFabric/SegmentService 不解析存储定位串的后续路径。
- 可以用 fake `StorageResolver` 验证 `file://`、`obs://`、`s3://` 的后续内容原样传入 resolver，并验证新增存储类型不需要修改 DataFabric/SegmentService。
- DataSystem 业务路径只依赖公开业务 API；`embedded` 服务端 adapter 额外依赖 `transfer/control_plane.h`，但不包含 HIXL/UCX 头文件。
- `embedded` 模式可以用 fake `SegmentDescProvider` 独立测试；业务 API 不暴露描述符导出/导入函数，公共头文件不包含 worker、brpc 或 protobuf 类型。
- TCP/UB 路径在 P0-P2 中保持现状，不因接入产生调用链变化。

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

enum class Priority : uint8_t {
    kHigh = 0,
    kMedium = 1,
    kLow = 2,
};

enum class LocalBufferKind : int {
    kHostMemory = 0,
    kDeviceMemory = 1,
    kFile = 2,
    kDisk = 3,
};

struct BufferOptions {
    LocalBufferKind kind = LocalBufferKind::kHostMemory;
    std::string location = "*";
    int32_t numaNode = -1;
    TransportType transportType = TransportType::kUnspec;
    std::string shmPath;
    size_t shmOffset = 0;
    bool internal = false;
    uint64_t globalAddress = 0;
};

enum class SegmentKind : int {
    kMemory = 0,  // peer 的内存资源
    kFile = 1,    // 文件资源，例如 file://host/path
    kObject = 2,  // OBS/S3 等对象资源
    kDisk = 3,    // 裸块设备或磁盘区间
};

struct SegmentInfo {
    struct Buffer {
        uint64_t base = 0;
        uint64_t length = 0;
        LocalBufferKind kind = LocalBufferKind::kHostMemory;
        std::string location;
        int32_t numaNode = -1;
    };

    SegmentKind kind = SegmentKind::kMemory;
    std::vector<Buffer> buffers;
};

struct Request {
    enum class OpCode { kRead, kWrite };

    OpCode opcode = OpCode::kRead;
    void *source = nullptr;
    SegmentID targetId = 0;
    uint64_t targetOffset = 0;
    size_t length = 0;
    Priority priority = Priority::kHigh;
    TransportType transportHint = TransportType::kUnspec;
    uint64_t deadlineNs = 0;
    std::string policyName;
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
    size_t transferredBytes = 0;
    // task 级错误详情；仅失败/超时/取消等状态有意义，其他状态为 K_OK。
    Status error;
};

struct TransferResult {
    // 调用级结果：只回答“这次 API 调用是否成功”。
    Status callStatus;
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
class SegmentConfig:
    localSegmentName: str = ""
    rpcAddress: str = ""
    rpcPort: int = 0
    # Python 只使用 p2p，不注入 SegmentDescProvider。


@dataclass(frozen=True)
class EngineConfig:
    deviceName: str = ""


@dataclass(frozen=True)
class DataFabricConfig:
    segment: SegmentConfig = SegmentConfig()
    engine: EngineConfig = EngineConfig()


class LocalBufferKind(Enum):
    HOST_MEMORY = 0
    DEVICE_MEMORY = 1
    FILE = 2
    DISK = 3


class SegmentKind(Enum):
    MEMORY = 0
    FILE = 1
    OBJECT = 2
    DISK = 3


@dataclass(frozen=True)
class BufferOptions:
    kind: LocalBufferKind = LocalBufferKind.HOST_MEMORY
    location: str = "*"
    numaNode: int = -1
    transportType: TransportType = TransportType.UNSPEC
    shmPath: str = ""
    shmOffset: int = 0
    internal: bool = False
    globalAddress: int = 0


@dataclass(frozen=True)
class SegmentBuffer:
    base: int
    length: int
    kind: LocalBufferKind
    location: str
    numaNode: int = -1


@dataclass(frozen=True)
class SegmentInfo:
    kind: SegmentKind
    buffers: tuple[SegmentBuffer, ...]


@dataclass(frozen=True)
class Request:
    opcode: RequestOpcode
    source: int
    targetId: SegmentID
    targetOffset: int
    length: int
    priority: Priority = Priority.HIGH
    transportHint: TransportType = TransportType.UNSPEC
    deadlineNs: int = 0
    policyName: Optional[str] = None


@dataclass(frozen=True)
class TransferTaskStatus:
    state: TransferState
    transferredBytes: int = 0
    error: Optional[Status] = None  # None 等价于 C++ 的 K_OK


@dataclass(frozen=True)
class TransferResult:
    callStatus: Status
    overall: TransferTaskStatus
    tasks: tuple[TransferTaskStatus, ...]
```
