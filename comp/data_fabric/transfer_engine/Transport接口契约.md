# Transport 接口契约

`Transport` 是 TransferEngine（TE）的传输后端扩展点。一个实例实现它能独立完成的一步搬运，例如从文件读到 DRAM、从本机 DRAM 写入远端 HBM，或从文件直接读入 HBM。**TE 组织整条路径，后端对自己受理的每一次搬运负责。** 一步可以由多条原生命令完成。

一个实例可以服务多个端点和对端。TE 只依赖三件事。`Query` 判断一段具体数据能否沿给定方向搬运，`Bind` 固定单个端点的访问依据，`Submit` 接管一次或多次搬运。后端自行准备和复用连接、队列、设备流，通过 `Poll` 返回每次尝试的结果。完整接入过程见 [UB 与 HIXL 适配示例](UB与HIXL适配.md)。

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
    bool allowHostStaging = true;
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
    virtual StatusCode Query(const Endpoint &src, uint64_t srcOffset,
                             const Endpoint &dst, uint64_t dstOffset,
                             uint64_t length, Limits *out) const = 0;
    virtual StatusCode Bind(const Endpoint &ep, Bytes *exportData) = 0;
    virtual StatusCode Unbind(BindingId id) = 0;
    virtual void Submit(const Operation *ops, size_t count,
                        StatusCode *accepted) = 0;
    virtual StatusCode Poll(Completion *out, size_t capacity, size_t *count) = 0;
    virtual StatusCode Cancel(AttemptId /*attemptId*/) { return K_NOT_SUPPORTED; }
    virtual StatusCode Quiesce() = 0;
};

StatusCode RegisterTransport(DataFabric &fabric, const std::string &name,
                             std::unique_ptr<Transport> instance);

} // namespace backend
} // namespace datasystem::transfer
```

除 `Cancel` 外，所有虚函数均须实现。不需要设备初始化或注册时，`Start` 可直接返回 `K_OK`，`Bind` 只保存访问依据。各接口不向外抛出异常。除明确标为可空的 `exportData` 外，TE 提供有效的输入和输出缓冲。参数、数组和输出指针只在本次调用期间有效。后端复制异步执行所需的元数据，持有登记引用，不能保存调用方的临时描述或输出指针。

### 2.1 装配与进度

| 接口 | 开发者需要实现的行为 | 结果和调用方动作 |
| --- | --- | --- |
| `RegisterTransport(fabric, name, instance)` | 由运行时实现。`fabric` 是目标运行时，`name` 在运行时内唯一，用于匹配后端描述和诊断。传入 `unique_ptr` 时转移所有权，私有配置和本地登记表的访问入口在构造时注入 | 成功返回 `K_OK`。空名称或空实例返回 `K_INVALID`，重名返回 `K_DUPLICATED`。失败不安装实例 |
| `Start()` | 由运行时在装配期间调用一次。初始化设备上下文、工作线程、队列和完成通知，准备好接收查询和绑定 | `K_OK` 后方可调度。失败时回滚已申请资源，注册入口返回启动错误并销毁该实例，其他实例继续工作 |

TE 对同一实例串行调用接口，不保证线程固定。不同实例可并行。后端将需要线程亲和性的操作交给所属线程。启动后，接口调用不得等待设备完成、连接建立、线程池名额或其他在途操作排空。慢注册和打开设备可按第 2.4 节异步推进。后台回调只更新后端私有状态，不直接回调 TE。

TE 持续推进待绑定和已受理工作，不依赖应用调用 `Wait`。后端须保证已接管工作的进度，完成队列满时保留尚未交付的结果并限制新受理量。`Query` 不预留额度。后台任务与回调须先登记尝试编号和所持引用，再使工作对设备或工作线程可见，防止快速完成先于记录建立。

### 2.2 端点及参数

| 字段 | 参数来源和含义 |
| --- | --- |
| `Endpoint.id` | TE 分配的 `BindingId`。在该运行时内标识一个已校验的端点及其授权版本，TE 按后端实例分别保存绑定。查询前即分配，可在绑定前使用。变更身份、代次、权限或范围时使用新编号 |
| `resource` | `Memory.address` 是授权起点在所属地址域内的地址，`kind` 为 DRAM 或 HBM，`device` 为所属设备编号，无关联设备时为 -1。`File.fileId` 在段发布实例内唯一，`File.offset` 是授权起点在该成员内的字节偏移 |
| `length`、`readable`、`writable` | 授权字节数及读写权限。源须可读，目的须可写。底层物理注册可能更大，不能扩大授权 |
| `local` | 执行方可从本地登记表解析该端点时为真，包括本地可打开的共享文件。网络传输的远端内存为假。该值相对于本步的执行方确定 |
| `descriptor` | 本地端点由运行时按 `id` 提供登记引用，字节串可为空。远端端点携带已由控制面验证的后端描述，按后端名称和格式版本解析。进程私有句柄只保存在创建进程 |

运行时在调用 `Query` 前建立 `id` 和登记记录的对应关系，直至放弃未绑定候选或 `Unbind` 成功后才撤销。内存记录提供实际登记起点、长度、地址域、分配来源、设备上下文和代次。文件记录提供发布实例、成员映射、访问方式及本地文件或设备引用。后端通过构造时注入的只读查找入口按 `id` 取得这些信息。绑定成功后须保持所依赖的记录有效。远端记录须能确定对端实例、获准范围、权限代次及后端所需凭据。禁止仅凭数值地址、设备号或 `FileID` 命中旧条目。

`srcOffset`、`dstOffset` 始终是相对各自授权起点的字节偏移，`length` 是本次搬运的字节数。TE 和后端都按下列顺序检查两端，换算原生地址时再检查加法溢出和参数宽度。

```text
length > 0
offset <= endpoint.length
length <= endpoint.length - offset
内存位置 = Memory.address + offset
存储位置 = 成员在底层设备中的起点 + File.offset + offset
```

### 2.3 Query 只读判断候选区间

`Query(src, srcOffset, dst, dstOffset, length, out)` 按源到目的的方向判断一步搬运。源和目的由本步的实际数据流决定，不能直接套用公开请求的读写方向。禁止创建连接、做物理注册、发送 I/O 或修改绑定。可在绑定前调用，绑定后可读取缓存的设备和登记信息。只有 `K_OK` 时 `*out` 有效，后端须完整填写。

| 结果 | 后端判断 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 该方向存在可用实现，返回限制。无需保证此时有空闲队列或现成连接 | 检查实际起点、长度、上限及中转限制，满足后才能提交 |
| `K_NOT_READY` | 缺少仅在绑定后才能得到的静态信息，如文件系统能力 | 只对候选端点执行 `Bind` 后复查。两端已绑定仍无法判断时排除该路径，不循环探测 |
| `K_NOT_SUPPORTED` | 组合、布局、方向或执行位置不支持 | 排除该候选，可尝试相同授权位置的其他路径 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 参数越界、权限不足或授权记录已失效 | 终止该项或交由宿主刷新位置，禁止以换后端绕过校验 |

`srcAlignment`、`dstAlignment`、`lengthAlignment` 和 `maxBytes` 均为正字节数。前两项按换算后的实际位置判定。若底层起点仅后端可见，后端负责校验并拒绝无法执行的布局。超出单次上限时可返回 `K_OK` 及上限供 TE 切分。TE 必须对最终分片重新判断，尤其是尾片。`maxBytes` 约束一次 `Operation`，后端可在内部执行多条原生命令。

`mayStageInHost` 表示执行该区间时是否可能使用额外主机内存中转。不能保证时返回 `true`。例如同一文件到同一 GPU，不同长度可能触发不同的 [cuFile 兼容路径](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/usage.html)。部署禁止中转时，TE 排除可能中转的候选和路径中的显式主机中转，并在每步设置 `allowHostStaging = false`。后端在实际派发前复核。若执行条件已改变，只能拒绝该路径或返回已接管操作的失败结果，禁止静默中转。

多步路径须使用同一块实际中转缓冲验证相邻两步。先确认读盘后端能写入该缓冲、网络后端能读出该缓冲，再开始该窗口的读盘。只验证两端都支持 DRAM 无法证明缓冲可共用。

### 2.4 Bind 绑定单个端点

`Bind(ep, exportData)` 将 `ep.id` 关联到一个可复用的端点。两端的绑定顺序任意，单个绑定可以服务多条连接。它只承诺该端点可被后续操作引用，具体连接和执行队列由后端按需准备。

- **本地端点。** 按登记引用取得或复用内存注册、文件或设备句柄。`exportData == nullptr` 表示只在本地使用。提供方需要发布时传入非空指针，后端在成功时写入可授权转交的描述。无需附加数据时写空串。控制面负责认证和分发，后端不得导出超范围的访问权。
- **远端端点。** `exportData` 为空指针。校验并保存 `descriptor`、对端身份和代次。依赖具体连接才能完成的原生导入可推迟到执行阶段。导入描述不授予分配、回收或转授权能力。
- **复用。** 逻辑绑定按授权区分，物理登记按实际范围、设备上下文和代次复用。撤销一个子区间不能使其他授权失效。若硬件只能授权整个登记区，跨隔离域访问须改用受信代理或拒绝。

| 返回值 | 绑定状态和后续动作 |
| --- | --- |
| `K_OK` | 绑定可用，TE 缓存并复用。切换发布身份或新增授权使用新编号 |
| `K_NOT_READY` | 后端已保留准备状态，尚不能提交。TE 以同一编号、相同端点和相同导出要求重试 `Bind`，后端只查询或推进原工作。放弃时调用 `Unbind` 收尾 |
| `K_TRY_AGAIN` | 没有接管准备工作或保留引用，TE 可按预算退避重试 |
| `K_DUPLICATED` | 编号已绑定或与正在准备的参数冲突，原记录不变 |
| 其他失败 | 不留下本次可提交的绑定，回滚本次部分登记。描述格式不支持返回 `K_NOT_SUPPORTED`，过期记录返回 `K_NOT_FOUND`，越权返回 `K_NOT_AUTHORIZED`，参数非法返回 `K_INVALID` |

非成功返回时不得使用导出结果。后台准备不能持有 `exportData` 指针。已进入撤销的编号不能重新激活。

### 2.5 Submit 逐项接管

`Operation.src` 和 `dst` 分别引用本实例已绑定的源和目的。`attemptId` 由 TE 为每次尝试分配，重试时更换。偏移及长度遵循第 2.2 节。`timeoutUs` 是进入 `Submit` 时本步剩余的微秒预算，0 仅代表不限时。`allowHostStaging` 是 TE 根据部署要求派生的内部硬约束，`true` 表示允许额外主机中转。两端本身使用 DRAM 不等于发生额外中转。

TE 不派发已过期的操作。后端在入口按单调时钟记录预算，扣除内部排队、重连和等待额度所耗时间。缺少执行上下文时可在接管后异步准备，或在未接管时明确退回。原生派发前复核绑定版本、权限、有效地址、方向、限制及剩余时间。接管后、原生派发前已过期，返回 `K_RPC_DEADLINE_EXCEEDED`、`UNCHANGED` 和 0 字节的终态。已派发的操作遵循第 2.6 节。

`Submit(ops, count, accepted)` 无整体返回码。`count > 0`，输入 `ops` 和输出 `accepted` 各有 `count` 项。每个 `accepted[i]` 独立决定 `ops[i]` 的归属。资源不足或内部异常时也必须写完所有结果，保留已经接管的项。

| 返回值 | 后端承诺 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 已受理，必须且只能通过 `Poll` 返回一次终态。同步完成的操作也遵守这一规则 | 保留关联绑定，禁止重复派发 |
| `K_TRY_AGAIN` | 暂无额度，未受理、无副作用、不会产生完成事件 | 在剩余预算内重新排队 |
| `K_NOT_SUPPORTED` | 当前组合或布局无法执行，未受理 | 在同一指定位置尝试其他合规路径 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 未受理，参数越界、权限不足或找不到有效绑定 | 停止该次尝试，禁止靠切换后端绕过授权或边界检查 |
| 其他错误 | 未受理，未访问数据且不会产生事件 | 按错误类型处理，实例停机时停止向其提交 |

除 `K_OK` 外，所有受理结果均须保证该项没有数据访问、没有保留异步工作且不会交付完成事件。一旦操作已交给设备或无法排除执行的可能，必须标为已受理。即使同批其他项失败，也不能把已提交的前缀退回给 TE。后端可以合并原生 I/O，但须为每个受理的编号独立报告结果。

### 2.6 Poll 交付终态

`Poll(out, capacity, count)` 的 `out` 是容量为 `capacity > 0` 的完成数组。`*count` 是本次实际写入的条数，只有前 `*count` 项有效。每条 `Completion` 用原 `attemptId` 对应一次受理，`status` 表示该项执行结果，`bytes` 和 `effect` 描述目的端变化。单项设备错误通过完成记录返回，`Poll` 本身仍返回 `K_OK`。

`Poll` 只交付访问已经结束的操作，不要求每个后台进度事件都上报。它非阻塞返回最多 `capacity` 条终态，允许乱序。无事件时返回 `K_OK` 且 `*count = 0`。轮询本身失败时返回非成功码且 `*count = 0`，尚未交付的结果仍由后端负责，TE 停止该实例的新提交并进行故障处理。后端不能因设备报错或收到取消就提前报告访问结束。

| `Completion` | 含义 |
| --- | --- |
| `K_OK`、`PREFIX`、`bytes == length` | 整个操作已完成，目的端满足约定的可见性，后端不再访问两端 |
| 非成功、`UNCHANGED`、`bytes == 0` | 确认目的范围未改变 |
| 非成功、`PREFIX` | 只写入了已知连续前缀，其余未改动。短读或短写按 `K_IO_ERROR` 返回，只有可安全重放时才可续传 |
| 非成功、`UNKNOWN` | 目的端影响范围不确定。`bytes` 仅计可确认的字节，不能据此认定前缀可用或重放写入 |

`bytes` 不得超过本次操作的 `length`，未确认任何字节时填 0。无法确认停止访问时保留在途状态。将多项合并成一个原生请求时，后端须保留编号映射。原生失败无法分辨各项影响时，分别按 `UNKNOWN` 报告。若需要精确的独立结果，选择更小的原生批次。可定位到某条连接的故障只隔离受影响的访问，无法推进整个实例时才报告实例级错误。

### 2.7 取消、解绑与停机

| 接口 | 输入及行为 | 返回值和责任 |
| --- | --- | --- |
| `Cancel(attemptId)` | 仅尝试取消该次已受理的操作，重复调用不增加终态。禁止为取消一项而破坏其他请求 | `K_OK` 表示接收取消意图，仍等原操作的 `Poll`。不支持独立取消返回 `K_NOT_SUPPORTED`，未知或已交付编号返回 `K_NOT_FOUND`。已确认取消用 `K_RPC_CANCELLED`，与正常完成竞争时返回真实执行结果 |
| `Unbind(id)` | TE 先停止新引用并满足撤权条件。后端撤销准备中的或已完成的绑定，解除本次引用，最后一个引用离开后才能释放共享登记 | `K_OK` 后不再使用该绑定。仍在准备、访问、清理或有终态未取走时返回 `K_NOT_READY`，由 TE 推进后重试。未知编号返回 `K_NOT_FOUND`。无法证明撤销安全时报告错误并隔离相关资源 |
| `Quiesce()` | TE 停止新绑定和提交后调用。后端停止接管，收尾待绑定工作并排空已接管的操作。可重复调用 | 未排空或终态未取走时返回 `K_NOT_READY`，TE 继续 `Poll` 并重试。`K_OK` 后不再产生新访问或完成，TE 再 `Unbind` 剩余编号并销毁实例。无法证明排空时保留引用并上报，禁止按成功卸载 |

停止接管后，新 `Bind` 和新 `Submit` 项返回 `K_SHUTTING_DOWN`。停机过程中仍须支持 `Poll`、`Cancel` 和 `Unbind`。TE 依据停止原因、原操作结果和时限形成公开状态。解除物理登记与业务空间归还分别执行，TE 不调用分配器归还业务空间。

## 3. 内存后端

| 环节 | 接入要求 |
| --- | --- |
| 能力 | 按源和目的的介质、设备、地址域、可达性及方向判断。单向能力不能推导出反向能力 |
| 本地绑定 | 根据授权记录取得实际登记范围，注册或复用设备资源。较大的底层登记不能放宽逻辑边界 |
| 远端绑定 | 保存对端授权描述和访问凭据，失效后停止新提交。连接可跨绑定复用，派发前校验其覆盖本次两端登记 |
| 执行 | 按 `Memory.address + 操作偏移` 寻址。队列对、网卡、设备流和厂商事件由各后端管理 |
| 完成 | 本地发送完成不足以证明远端可见时，补充远端确认或设备同步后再交付成功 |

设备内存写入成功后，消费者按约定同步并随后提交的工作应能读取新数据。后端负责在交付终态前完成所需的设备同步或远端确认。并发运行且未参与同步的算子不在保证范围内。文件写入成功保证约定读路径可见，持久化由独立能力保证。

本地复制后端可只保存已验证地址。RDMA 后端可把内存注册和连接信息保存在同一实例的内部表中。两者都无需实现业务内存分配、直接访问映射、选路策略或副本管理。

## 4. SSD 后端

文件端同样按候选区间查询、按端点绑定、按尝试提交和交付结果。`FileID` 只在确定的段发布实例内唯一。绑定时由提供方将已验证的段、成员、授权起点、访问方式和代次解析为本次端点。后端按 `BindingId` 查询本地文件或设备上下文，不能单独以 `FileID` 作为跨段缓存键。

### 4.1 位置换算

`File.offset` 表示授权起点在成员内的字节偏移。TE 从公开的 `targetOffset` 扣除该起点得到操作偏移。后端加回一次 `File.offset`，再按成员映射加上底层子空间起点。内存端遵循同样的基址换算。读操作的文件在源端，写操作的文件在目的端。

例如授权从成员内 8 MiB 开始，读取其中偏移 64 KiB 处的 8 KiB。公开请求使用 `targetOffset = 8 MiB + 64 KiB`，后端操作的 `srcOffset = 64 KiB`。若成员从命名空间第 0 字节开始，逻辑块大小为 4 KiB，则起始 LBA 为 2064，块数为 2。

### 4.2 原生接口适配

| 后端 | 绑定和提交 | 完成与异常 |
| --- | --- | --- |
| [io_uring](https://man7.org/linux/man-pages/man3/io_uring_prep_read.3.html) | 绑定本机 fd 或已登记文件索引，按字节偏移填 SQE，用 `user_data` 关联原操作 | 读取原操作 CQE 的 `res`。[取消请求](https://man7.org/linux/man-pages/man3/io_uring_prep_cancel.3.html)有独立结果，不能当作原操作完成。需处理短 I/O |
| [SPDK bdev](https://spdk.io/doc/bdev_pg.html) | 绑定设备描述符，执行时使用所属线程的 I/O channel。按选用的字节或块接口检查对齐，按需换算 LBA | [原生提交](https://spdk.io/doc/group__bdev__io__submit__functions.html)成功后由回调写入后端完成队列。若已向 TE 受理，后续即使原生提交失败也要交付终态。释放原生 I/O 对象后仍须保留可供 `Poll` 取走的结果 |
| [GDS / cuFile](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/cufile-api-functional-specification.html) | 本机注册文件句柄，按需登记设备缓冲，分别传入文件偏移和缓冲区偏移 | 关联每项完成记录，检查实际完成字节和设备同步条件。不能用批次取消请求代替单项终态，也不能把兼容路径当成无主机中转 |

共享文件和远端块设备可由能直接打开它们的节点执行。远端私有盘在持盘方绑定，发起方不得将对端的 fd 当作本地句柄。若存储后端只能读到 DRAM，TE 在后续阶段衔接网络或设备传输。文件空间管理、业务版本发布和可选持久化均在传输契约之外。

## 5. 接入验收

1. 只注册一个内存回环实现和一个文件实现，分别验证内存读写、同段不同文件同偏移、跨段相同成员号以及非零授权起点。
2. 同批三项分别返回 `K_OK`、`K_TRY_AGAIN` 和 `K_NOT_SUPPORTED`。只对后两项重新选择可行执行方式，首项只交付一次。重复或失效的尝试编号不得计入当前请求。
3. 验证完成乱序、短读、未知写入结果、取消后原操作成功、取消不受支持、单项超时与迟到完成。任何时候都不能提前解除仍被使用的绑定。
4. 禁止主机中转时排除可能中转的后端和显式主机中转路径。仅支持文件到 DRAM 的后端可与设备拷贝后端组合，返回一个公开请求结果。
5. 验证启动失败、设备移除、轮询故障、未排空时的 `Quiesce` 和最终解绑。后端销毁时不得遗留可访问调用方空间的工作。
6. 同一对端点变更偏移或长度，验证对齐、直达判断、分片后的尾片和派发前条件变化。两步均支持 DRAM 但无法共用一块缓冲时，禁止直接串联。
7. 慢绑定期间其他请求仍能收取终态。重复 `Bind` 不重复注册，放弃时可撤销。共享物理登记的两个授权独立解绑。端点绑定成功后改变连接代次，验证旧连接不执行新访问。
