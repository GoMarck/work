# Transport 接口契约

`Transport` 是 TransferEngine（TE）的传输后端扩展点。一个实例实现它能独立完成的一步搬运，例如从文件读到 DRAM、从本机 DRAM 写入远端 HBM，或从文件直接读入 HBM。**TE 组织整条路径，后端对自己受理的每一次搬运负责。** 一步可以由多条原生命令完成。

## 1. 从请求到后端操作

调用方提交[公开请求](../P0_API设计.md)。TE 按方向确定源和目的，校验授权，选择一条满足约束的路径，并按后端限制分片。各阶段按每次尝试分配独立的 `attemptId`，在该运行时内不复用。请求下标、阶段依赖、剩余预算和重试记录由 TE 保存。

| 读取场景 | TE 下发的操作 | 后端看到的端点 |
| --- | --- | --- |
| 远端 DRAM 到本地 HBM | 支持设备直写的网络后端执行一步 | 已导入的远端内存与本地设备内存 |
| 本机文件到 HBM | 可直达时由存储后端执行一步 | 文件与已登记的设备内存 |
| 本机文件经 DRAM 到 HBM | 文件读完成后，设备拷贝后端再执行一步 | 第一步是文件和主机内存，第二步是主机和设备内存 |
| A 的私有 SSD 到 B 的 HBM | A 的执行方读盘，数据就绪后由网络后端写 B 的 HBM | A 使用自己的文件绑定，网络后端只接收内存端点 |

一个后端可以在内部管理硬件队列、原生批次和必要的设备同步。需要另一个后端才能完成的操作由 TE 编排。不得在插件内递归提交公开请求、替换成员、申请业务区间或自行发布副本。存储后端只实现文件与内存的组合即可。

## 2. C++17 接口

声明位于公开 API 的 `datasystem::transfer` 命名空间下。`FileID` 和 `DataFabric` 取自[公开声明](../P0_API设计.md)，`StatusCode` 沿用 `datasystem/utils/status.h`。这是进程内源代码接口，动态加载边界可另行适配。接口中不出现厂商 SDK 类型。

```cpp
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace datasystem::transfer {
namespace backend {

using Bytes = std::vector<std::byte>;
using BindingId = uint64_t;
using AttemptId = uint64_t;

struct Memory {
    enum class Kind { DRAM, HBM };
    Kind kind;
    uint64_t address;
    int32_t device;
};

struct File {
    FileID fileId;
    uint64_t offset;
};

struct Endpoint {
    BindingId id;
    std::variant<Memory, File> resource;
    uint64_t length;
    bool local, readable, writable;
    Bytes descriptor;
};

struct Limits {
    uint64_t srcAlignment = 1, dstAlignment = 1, lengthAlignment = 1;
    uint64_t maxBytes = UINT64_MAX;
    bool mayStageInHost = true;
};

struct Operation {
    AttemptId attemptId;
    BindingId src, dst;
    uint64_t srcOffset, dstOffset, length;
    uint64_t timeoutUs;
};

struct Completion {
    enum class Effect { UNCHANGED, PREFIX, UNKNOWN };
    AttemptId attemptId;
    StatusCode status;
    uint64_t bytes;
    Effect effect;
};

class Transport {
public:
    virtual ~Transport() = default;
    virtual StatusCode Start() = 0;
    virtual StatusCode Query(const Endpoint &src, const Endpoint &dst,
                             Limits *out) const = 0;
    virtual StatusCode Bind(const Endpoint &ep, Bytes *exportData) = 0;
    virtual StatusCode Unbind(BindingId id) = 0;
    virtual void Submit(const Operation *ops, size_t count,
                        StatusCode *accepted) = 0;
    virtual StatusCode Poll(Completion *out, size_t capacity, size_t *count) = 0;
    virtual StatusCode Cancel(AttemptId) { return K_NOT_SUPPORTED; }
    virtual StatusCode Quiesce() = 0;
};

StatusCode RegisterTransport(DataFabric &fabric, const std::string &name,
                             std::unique_ptr<Transport> instance);

} // namespace backend
} // namespace datasystem::transfer
```

除 `Cancel` 外，所有虚函数均须实现。无需特殊初始化或硬件注册的后端可直接完成 `Start` 或只保存绑定信息。所有输出参数由调用方提供，跨接口不抛出异常。`Submit` 必须逐项填写结果，包括资源不足和内部异常路径。`Query` 与 `Bind` 传入的描述只在调用期间有效，后端必须复制异步执行所需的数据。

### 2.1 注册、并发与停机

1. **注册。** 运行时装配阶段通过 `RegisterTransport` 注入实例，实例构造时接收后端私有配置。名称在同一运行时内唯一，仅用于接入、匹配描述符和诊断。空名称或空实例返回 `K_INVALID`，重名返回 `K_DUPLICATED`。调用时转移所有权。运行时调用一次 `Start`，成功后才允许查询或绑定。失败时销毁该实例并返回启动错误，其他后端不受影响。
2. **并发。** TE 对同一实例串行调用接口，不保证调用线程固定。不同实例可并行。需要线程亲和性的后端将原生操作交给所属线程。`Submit`、`Poll`、`Cancel` 和 `Quiesce` 不等待设备完成。后台线程或回调只能更新后端私有状态，统一由 `Poll` 对外交付。TE 在有在途操作时持续推进，不依赖应用调用 `Wait`。
3. **排空。** 停止新提交和新绑定后调用 `Quiesce`。仍有活动或未取走的结果时返回 `K_NOT_READY`，TE 继续 `Poll` 并重试。`K_OK` 表示所有已受理操作的终态均已取走，后端已停止访问相关资源。TE 随后解除剩余绑定并销毁实例。若无法证明已排空，隔离受影响的绑定并上报故障，不能按成功卸载。

### 2.2 能力与绑定

- `Query(src, dst, &limits)` 只判断给定方向和端点是否具备一步搬运的条件，可在绑定前调用。源须可读，目的须可写。`K_NOT_SUPPORTED` 表示不能执行该组合。`K_OK` 返回源起点、目的起点和长度的字节对齐要求、单次字节上限及是否可能使用额外主机中转。对齐值和上限均须为正，起点按实际内存地址或底层存储位置判断。无法保证直达时保留 `mayStageInHost = true`。部署要求禁止主机中转时，TE 同时检查各步能力及路径中的显式中转区。
- `BindingId` 是运行时分配的本地标识，唯一对应一个已验证的端点和授权版本。TE 按后端实例保存绑定。端点变更后使用新标识，不能覆盖仍在使用的旧绑定。`local` 表示执行节点可在本地解析该端点，判断依据是实际可达方式。`descriptor` 提供本地登记引用或经控制通道验证的远端描述。按后端名称和格式版本匹配，无法识别时拒绝绑定。端点可覆盖缓冲区、整个成员或获准的子区间，`length` 始终以字节计。
- `Bind(ep, &exportData)` 成功后，实例按 `ep.id` 保存执行所需的本地状态。提供方如需发布，返回可经授权传递的后端描述。无需导出时清空输出。控制面负责认证、段身份和版本匹配。原生句柄留在创建进程。失败须回滚本次绑定，不留下可提交的半成品。绑定可跨请求复用。
- `Unbind(id)` 撤销本实例的绑定。TE 在停止新访问、关联操作已结束并满足撤权条件后调用。仍有占用返回 `K_NOT_READY`。成功后不得继续访问该绑定。解除硬件登记、关闭后端自有句柄与归还业务空间分别执行。

### 2.3 提交、完成与取消

`Operation` 的源和目的已经按数据流排序。两个偏移均相对各自绑定的授权起点。TE 先校验 `offset <= lengthOfEndpoint` 及 `length <= lengthOfEndpoint - offset`，后端检查最终地址、对齐和原生参数宽度。`Operation::timeoutUs` 是 TE 下发时当前步骤剩余的微秒数，0 仅代表没有时限。已过期的请求不再下发。每次重试重新计算剩余预算并生成新编号。

`Submit` 接收非空数组。输入和结果数组只在调用期间有效，后端自行保留异步操作需要的内容。每个 `accepted[i]` 独立决定该项归属。

| 返回值 | 后端承诺 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 已受理，必须且只能通过 `Poll` 返回一次终态。同步完成的操作也遵守这一规则 | 保留关联绑定，禁止重复派发 |
| `K_TRY_AGAIN` | 暂无额度，未受理、无副作用、不会产生完成事件 | 在剩余预算内重新排队 |
| `K_NOT_SUPPORTED` | 当前组合或布局无法执行，未受理 | 在同一指定位置尝试其他合规路径 |
| 其他错误 | 未受理，未访问目标且不会产生事件 | 按错误类型处理，授权或边界错误不得靠切换后端绕过 |

一旦操作已交给设备或无法排除执行的可能，必须标为已受理。即使同批其他项失败，也不能把已提交的前缀退回给 TE。后端可以合并原生 I/O，但须为每个受理的编号独立报告结果。

`Poll` 只交付访问已经结束的操作，不要求每个后台进度事件都上报。它非阻塞返回最多 `capacity` 条终态，允许乱序。无事件时返回 `K_OK` 且 `*count = 0`。轮询本身失败时返回非成功码且 `*count = 0`，尚未交付的结果仍由后端负责，TE 停止该实例的新提交并进行故障处理。后端不能因设备报错或收到取消就提前报告访问结束。

| `Completion` | 含义 |
| --- | --- |
| `K_OK`、`PREFIX`、`bytes == length` | 整个操作已完成，目的端满足约定的可见性，后端不再访问两端 |
| 非成功、`UNCHANGED`、`bytes == 0` | 确认目的范围未改变 |
| 非成功、`PREFIX` | 只写入了已知连续前缀，其余未改动。短读或短写按 `K_IO_ERROR` 返回，只有可安全重放时才可续传 |
| 非成功、`UNKNOWN` | 目的端影响范围不确定。`bytes` 仅计可确认的字节，不能据此认定前缀可用或重放写入 |

`bytes` 不得超过本次操作的 `length`，未确认任何字节时填 0。无法确认停止访问时保留在途状态。`Cancel` 只尝试停止指定编号，重复取消不得产生额外完成。成功受理取消也要等待原操作的终态。确认取消时用 `K_RPC_CANCELLED`，若取消与成功竞争则按实际结果报告。只支持整批取消且会影响其他请求时返回 `K_NOT_SUPPORTED`。TE 依据停止原因、原操作结果和时限形成公开状态。业务分配的回收由所有者另行决定。

## 3. 内存后端

| 环节 | 接入要求 |
| --- | --- |
| 能力 | 按源和目的的介质、设备、地址域、可达性及方向判断。单向能力不能推导出反向能力 |
| 本地绑定 | 根据授权记录取得实际登记范围，注册或复用设备资源。较大的底层登记不能放宽逻辑边界 |
| 远端绑定 | 根据对端授权描述建立或复用会话。地址、访问键和设备上下文只对该绑定有效，失效后停止新提交 |
| 执行 | 按 `Memory.address + 操作偏移` 寻址。队列对、网卡、设备流和厂商事件由各后端管理 |
| 完成 | 本地发送完成不足以证明远端可见时，补充远端确认或设备同步后再交付成功 |

本地复制后端可只保存已验证地址。RDMA 后端可把内存注册和连接信息保存在同一实例的内部表中。两者都无需实现业务内存分配、直接访问映射、选路策略或副本管理。

## 4. SSD 后端

文件端同样使用 `Query → Bind → Submit → Poll → Unbind`。`FileID` 只在确定的段发布实例内唯一。绑定时由提供方将已验证的段、成员、授权起点、访问方式和代次解析为本次端点。后端按 `BindingId` 查询本地文件或设备上下文，不能单独以 `FileID` 作为跨段缓存键。

### 4.1 位置换算

`File.offset` 表示授权起点在成员内的字节偏移。TE 从公开的 `targetOffset` 扣除该起点得到操作偏移。后端加回一次 `File.offset`，再按成员映射加上底层子空间起点。内存端遵循同样的基址换算。读操作的文件在源端，写操作的文件在目的端。

例如授权从成员内 8 MiB 开始，读取其中偏移 64 KiB 处的 8 KiB。公开请求使用 `targetOffset = 8 MiB + 64 KiB`，后端操作的 `srcOffset = 64 KiB`。若成员从命名空间第 0 字节开始，逻辑块大小为 4 KiB，则起始 LBA 为 2064，块数为 2。

### 4.2 原生接口适配

| 后端 | 绑定和提交 | 完成与异常 |
| --- | --- | --- |
| [io_uring](https://man7.org/linux/man-pages/man3/io_uring_prep_read.3.html) | 绑定本机 fd 或已登记文件索引，按字节偏移填 SQE，用 `user_data` 关联原操作 | 读取原操作 CQE 的 `res`。[取消请求](https://man7.org/linux/man-pages/man3/io_uring_prep_cancel.3.html)有独立结果，不能当作原操作完成。需处理短 I/O |
| [SPDK bdev](https://spdk.io/doc/bdev_pg.html) | 绑定设备描述符及所属线程的 I/O channel。按选用的字节或块接口检查对齐，按需换算 LBA | [原生提交](https://spdk.io/doc/group__bdev__io__submit__functions.html)成功后由回调写入后端完成队列。若已向 TE 受理，后续即使原生提交失败也要交付终态。释放原生 I/O 对象后仍须保留可供 `Poll` 取走的结果 |
| [GDS / cuFile](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/cufile-api-functional-specification.html) | 本机注册文件句柄，按需登记设备缓冲，分别传入文件偏移和缓冲区偏移 | 关联每项完成记录，检查实际完成字节和设备同步条件。不能用批次取消请求代替单项终态，也不能把兼容路径当成无主机中转 |

共享文件和远端块设备可由能直接打开它们的节点执行。远端私有盘在持盘方绑定，发起方不得将对端的 fd 当作本地句柄。若存储后端只能读到 DRAM，TE 在后续阶段衔接网络或设备传输。文件空间管理、业务版本发布和可选持久化均在传输契约之外。

## 5. 接入验收

1. 只注册一个内存回环实现和一个文件实现，分别验证内存读写、同段不同文件同偏移、跨段相同成员号以及非零授权起点。
2. 同批三项分别返回 `K_OK`、`K_TRY_AGAIN` 和 `K_NOT_SUPPORTED`。只对后两项重新选择可行执行方式，首项只交付一次。重复或失效的尝试编号不得计入当前请求。
3. 验证完成乱序、短读、未知写入结果、取消后原操作成功、取消不受支持、单项超时与迟到完成。任何时候都不能提前解除仍被使用的绑定。
4. 禁止主机中转时排除可能中转的后端和显式主机中转路径。仅支持文件到 DRAM 的后端可与设备拷贝后端组合，返回一个公开请求结果。
5. 验证启动失败、设备移除、轮询故障、未排空时的 `Quiesce` 和最终解绑。后端销毁时不得遗留可访问调用方空间的工作。
