# Transport 接口契约

`Transport` 是 TransferEngine（TE）的传输后端扩展点。一个实例实现它能独立完成的一步搬运，例如从文件读到 DRAM、从本机 DRAM 写入远端 HBM，或从文件直接读入 HBM。**TE 组织整条路径，后端对自己受理的每一次搬运负责。** 一步可以由多条原生命令完成。

一个实例可以服务多块内存、多个文件和多个对端。`RegisterBuffer` 和 `RegisterFile` 分别为已有的内存和文件成员准备访问能力。`Query` 和 `Submit` 使用同一种 `Operation`。后端按需复用连接、队列和设备流，通过 `Poll` 返回每次尝试的结果。完整接入过程见 [UB 与 HIXL 适配示例](UB与HIXL适配.md)。

## 1. 从请求到后端操作

TE 解析[公开请求](../P0_API设计.md)中的地址、段和文件成员，校验授权并固定本次访问依赖的登记记录。每一步都以**执行方的一块本地内存**为 `local`，以另一块内存或一个文件成员为 `target`。`READ` 从 `target` 读入 `local`，`WRITE` 从 `local` 写到 `target`。两块内存都在本地时，由 TE 选择本步的本地缓冲和目标缓冲。

| 用户读取场景 | 执行方及本步方向 | `local` | `target` |
| --- | --- | --- | --- |
| 远端 DRAM 到本地 HBM | 接收方 `READ` | 本机 HBM | 导入的远端 DRAM |
| 文件直接读入 GPU | 可直接打开文件的节点 `READ` | 本机 HBM | 文件成员 |
| 文件经主机内存读入 GPU | 本机先 `READ`，再 `WRITE` | 两步共用同一块 DRAM | 第一步是文件，第二步是 HBM |
| A 的私有 SSD 到 B 的 HBM | A 先 `READ`，再向 B `WRITE` | A 的中转 DRAM | 第一步是 A 的文件，第二步是 B 的 HBM |

每一步可以继续分片。TE 保存公开请求下标、阶段依赖、剩余预算和在途引用，提交时为每次尝试分配独立的 `attemptId`。同一登记记录可跨分片和请求复用。

一个后端可以在内部管理硬件队列、原生批次和必要的设备同步。需要另一个后端才能完成的操作由 TE 编排。不得在插件内递归提交公开请求、替换成员、申请业务区间或自行发布副本。存储后端只实现文件与内存的组合即可。

## 2. C++17 接口

声明位于公开 API 的 `datasystem::transfer` 命名空间下。`Request`、`SegmentID`、`FileID` 和 `TransferEngine` 取自[公开声明](../P0_API设计.md)，`Status` 沿用 `datasystem/utils/status.h`。这是进程内源代码接口，动态加载边界可另行适配。接口中不出现厂商 SDK 类型。

```cpp
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace datasystem::transfer {
namespace backend {

using Bytes = std::vector<std::byte>;
using AttemptId = uint64_t;

struct BufferDesc {
    enum class Kind { DRAM, HBM };
    uint64_t address, length;
    uint64_t registrationBase, registrationLength;
    Kind kind;
    int32_t device;
    bool local, readable, writable;
    uint64_t generation;
    const Bytes *Attributes(const std::string &backend) const;
};

struct FileDesc {
    SegmentID segmentId;
    FileID fileId;
    uint64_t capacity, baseOffset, alignment;
    bool local, readable, writable;
    uint64_t generation;
    const Bytes *Attributes(const std::string &backend) const;
};

using DescRef = std::variant<std::reference_wrapper<const BufferDesc>,
                             std::reference_wrapper<const FileDesc>>;

struct Operation {
    Request::OpCode opcode;
    std::reference_wrapper<const BufferDesc> local;
    uint64_t localOffset;
    DescRef target;
    uint64_t targetOffset;
    uint64_t length;
    AttemptId attemptId = 0;
    uint64_t timeoutUs = 0;
    bool allowHostStaging = true;
};

struct Limits {
    uint64_t localAlignment = 1, targetAlignment = 1, lengthAlignment = 1;
    uint64_t maxBytes = UINT64_MAX;
    bool mayStageInHost = true;
};

struct Completion {
    enum class Effect { UNCHANGED, PREFIX, UNKNOWN };
    AttemptId attemptId;
    Status status;
    uint64_t bytes;
    Effect effect;
};

class Transport {
public:
    virtual ~Transport() = default;
    virtual Status Start() = 0;

    virtual Status RegisterBuffer(const BufferDesc &buffer, Bytes *exportData = nullptr) = 0;
    virtual Status UnregisterBuffer(const BufferDesc &buffer) = 0;

    virtual Status RegisterFile(const FileDesc & /*file*/, Bytes * /*exportData*/ = nullptr)
    {
        return Status(K_NOT_SUPPORTED, "File registration is not supported");
    }
    virtual Status UnregisterFile(const FileDesc & /*file*/)
    {
        return Status(K_NOT_SUPPORTED, "File unregistration is not supported");
    }

    virtual Status Query(const Operation &op, Limits &out) const = 0;
    virtual Status Submit(const std::vector<Operation> &ops, std::vector<Status> &accepted) = 0;
    virtual Status Poll(size_t maxCount, std::vector<Completion> &out) = 0;
    virtual Status Cancel(AttemptId /*attemptId*/)
    {
        return Status(K_NOT_SUPPORTED, "Per-attempt cancellation is not supported");
    }
    virtual Status Quiesce() = 0;
};

Status RegisterTransport(TransferEngine &te, const std::string &name,
                         std::unique_ptr<Transport> instance);

} // namespace backend
} // namespace datasystem::transfer
```

**实现要求。** 所有后端都实现内存注册与注销，每一步都有本地内存。无需物理注册的实现只校验并复用访问依据。支持文件或块设备的后端成对覆盖 `RegisterFile` 和 `UnregisterFile`。其余后端沿用默认实现，并在 `Query` 中拒绝文件目标。`Cancel` 可选，其他虚函数必选。

**状态。** 所有后端操作都返回 `datasystem::Status`。成功用 `Status::OK()`，失败用 `Status(code, message)` 或传递底层错误，保留失败阶段和原因。下文的 `K_*` 均指 `status.GetCode()`，用 `IsOk()` 判断成功。`accepted[i]` 和 `Completion.status` 同样携带完整状态。TE 按错误码决策，诊断信息不得泄露访问凭据。接口不向外抛出异常。

**参数和持有期。** 必填对象使用引用。`exportData` 允许调用方省略导出，`Attributes` 可返回空指针表示属性缺失，`unique_ptr` 表达实例所有权转移。批量输入和输出容器由 TE 持有，后端不得在返回后引用容器或其中的元素。异步执行时按值保存操作，描述引用的有效期见第 2.2 节。TE 可预留并复用结果容器容量，后端在接管操作或取走完成记录前准备好输出空间。

### 2.1 装配与进度

| 接口 | 开发者需要实现的行为 | 结果和调用方动作 |
| --- | --- | --- |
| `RegisterTransport(te, name, instance)` | 由 TE 实现。`te` 是目标引擎实例，`name` 在该实例内唯一，用于匹配后端描述和诊断。传入 `unique_ptr` 时转移所有权，私有配置在构造时注入，TE 直接传入已解析的资源描述 | 成功返回 `K_OK`。空名称或空实例返回 `K_INVALID`，重名返回 `K_DUPLICATED`。失败不安装实例 |
| `Start()` | 由 TE 在装配期间调用一次。初始化设备上下文、工作线程、队列和完成通知，准备好接收查询和资源注册 | `K_OK` 后方可调度。失败时回滚已申请资源，注册入口返回启动错误并销毁该实例，其他实例继续工作 |

TE 对同一实例串行调用接口，不保证线程固定。不同实例可并行。后端将需要线程亲和性的操作交给所属线程。启动后，接口调用不得等待设备完成、连接建立、线程池名额或其他在途操作排空。慢注册和打开设备可按第 2.4 节异步推进。后台回调只更新后端私有状态，不直接回调 TE。

TE 持续推进待注册和已受理工作，不依赖应用调用 `Wait`。后端须保证已接管工作的进度，完成队列满时保留尚未交付的结果并限制新受理量。`Query` 不预留额度。后台任务与回调须先登记尝试编号和所持引用，再使工作对设备或工作线程可见，防止快速完成先于记录建立。

### 2.2 资源描述、位置和有效期

`BufferDesc` 和 `FileDesc` 是 TE 登记或导入记录中供后端读取的部分。`Operation.local` 借用一份本地内存描述，`target` 通过 `DescRef` 借用内存或文件描述。C++17 的 `std::reference_wrapper` 允许复制和重新赋值操作，保留对原记录的非空引用。构造时直接传入描述对象，读取时用 `.get()`。后端直接使用所传记录，不需要回查 TE 的地址索引。

| 字段 | 含义 |
| --- | --- |
| `BufferDesc.address / length` | 内存描述覆盖的起始地址和字节数。`kind` 与 `device` 描述介质和设备，无关联设备时为 -1 |
| `registrationBase / registrationLength` | 该内存所属底层登记区的起点和长度，须覆盖可见范围。后端按实际设备注册范围保存原生句柄及对应基址，可跨多个逻辑缓冲复用 |
| `FileDesc.segmentId / fileId` | 当前 TE 实例的段引用和段内文件成员。`FileDesc` 对应整个成员，同一成员中的多个 `StorageExtent` 共用一份描述 |
| `capacity / baseOffset / alignment` | 成员可寻址字节数、成员在底层文件或设备中的起点、基础字节对齐。具体后端的额外限制由 `Query` 给出 |
| `local / readable / writable` | 资源在本步执行节点能否本地解析、是否可读、是否可写。本地可打开的共享文件也可以是 `local`。源须可读，目的须可写 |
| `generation` | 该记录对应的资源代次，结合所属实例及地址域或段发布实例判断有效性。物理登记更新、业务分配复用与授权变更分别校验 |
| `Attributes(backend)` | TE 按注册的后端名称提供只读属性，缺少时返回 `nullptr`。本地属性可描述地址域、分配来源、设备上下文或文件访问依据。远端属性含经验证的对端实例、版本和导入数据。字节串与记录同寿命，进程私有句柄不能跨进程传递 |

**授权与持有。** TE 与受信执行方在受理时同时校验发布、权限、分配代次和范围，取得实际访问所需的引用。共享登记可以大于本次授权。后端仅可访问操作指定的字节，扩读或读改写若超出授权须另行获得许可。TE 持有在途引用直至收到终态，空间归还仍由所有者决定。

**描述稳定性。** TE 为记录提供稳定地址。只做查询时至少覆盖本次调用。注册成功或进入准备中后，TE 保持同一份记录及其依赖有效，直至该后端完成对应注销或准备失败且已回滚。更新登记或导入信息时发布新的只读记录，旧记录单独排空。后端可以在持有期间按对象地址复用状态，必须在注销成功前清除关联。跨进程重新构造记录，不能用进程内指针、裸地址、文件句柄数值或单独的 `FileID` 识别旧资源。

**操作坐标。** `Operation.local` 必须引用执行方本地的 `BufferDesc`。`localOffset` 和 `targetOffset` 均相对各自描述起点，以字节计。TE 将公开请求转换为本步操作时，内存地址先校验不低于对应起点再相减，文件偏移沿用成员坐标。下表中 `local` 表示 `op.local.get()`，内存目标同样取出引用后再换算。

| 位置 | TE 生成操作偏移 | 后端还原实际位置 |
| --- | --- | --- |
| 本地内存 | 本地访问地址减 `local.address` | `local.address + localOffset` |
| 目标内存 | 目标发布地址减目标 `BufferDesc.address` | `address + targetOffset` |
| 目标文件或设备 | 从成员起点计算的字节偏移 | `baseOffset + targetOffset` |

两端分别检查 `length > 0`、`offset <= size` 和 `length <= size - offset`。内存的 `size` 取 `length`，文件的 `size` 取 `capacity`。再检查授权子区间、实际地址加法溢出、对齐和原生参数宽度。

### 2.3 Query 只读判断候选区间

`Query(op, out)` 根据本步的 `opcode`、两份描述、偏移、长度和中转约束判断可行性。查询时 `attemptId` 可以为 0。禁止创建连接、做物理注册、发送 I/O 或修改注册状态。可在注册前调用，注册后可读取缓存的设备和登记信息。只有 `K_OK` 时 `out` 有效，后端须完整填写。

| 结果 | 后端判断 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 该方向存在可用实现，返回限制。无需保证此时有空闲队列或现成连接 | 检查实际起点、长度、上限及中转限制，满足后才能提交 |
| `K_NOT_READY` | 缺少仅在注册后才能得到的静态信息，如文件系统能力 | 按资源类型调用 `RegisterBuffer` 或 `RegisterFile` 后复查。两端均已注册仍无法判断时排除该路径，不循环探测 |
| `K_NOT_SUPPORTED` | 组合、布局、方向或执行位置不支持 | 排除该候选，可尝试相同授权位置的其他路径 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 参数越界、权限不足或授权记录已失效 | 终止该项或交由宿主刷新位置，禁止以换后端绕过校验 |

`localAlignment`、`targetAlignment`、`lengthAlignment` 和 `maxBytes` 均为正字节数。前两项按换算后的实际位置判定。若底层起点仅后端可见，后端负责校验并拒绝无法执行的布局。超出单次上限时可返回 `K_OK` 及上限供 TE 切分。TE 必须对最终分片重新判断，尤其是尾片。`maxBytes` 约束一次 `Operation`，后端可在内部执行多条原生命令。

`mayStageInHost` 表示执行该区间时是否可能使用额外主机内存中转。不能保证时返回 `true`。例如同一文件到同一 GPU，不同长度可能触发不同的 [cuFile 兼容路径](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/usage.html)。部署禁止中转时，TE 排除可能中转的候选和路径中的显式主机中转，并在每步设置 `allowHostStaging = false`。后端在实际派发前复核。若执行条件已改变，只能拒绝该路径或返回已接管操作的失败结果，禁止静默中转。

多步路径须使用同一块实际中转缓冲验证相邻两步。先确认读盘后端能写入该缓冲、网络后端能读出该缓冲，再开始该窗口的读盘。只验证两端都支持 DRAM 无法证明缓冲可共用。

### 2.4 内存和文件注册

`TransferEngine::RegisterBuffer(const Buffer &)` 接入调用方持有的内存，将地址范围关联到已有的归属记录。`Transport::RegisterBuffer(const BufferDesc &, Bytes *)` 由 TE 调用，只负责具体后端的访问准备。一次 TE 登记可以对应零个或多个后端注册，后端不接收 ME 实例，也不负责释放分配。

TE 在登记、导入或首次使用时调用注册接口，按后端实例和描述复用结果。两端可独立注册，次序任意。后端按需准备与特定对端、设备或线程有关的连接、队列和流。两端分别注册成功后，具体组合仍须满足 `Query` 返回的限制。

| 接口与场景 | 后端实现要求 |
| --- | --- |
| `RegisterBuffer(buffer, exportData)`，本地内存 | 根据底层登记范围、地址域和设备取得或复用原生注册。无需物理登记时验证该内存可用于本后端 |
| `RegisterBuffer(buffer)`，远端内存 | 校验对端实例、登记代次和导入属性，保留访问依据。原生导入依赖连接时可推迟到执行阶段。禁止在本机注册对端虚拟地址 |
| `RegisterFile(file, exportData)`，文件或块设备 | 根据成员映射和访问依据打开或引用文件、块设备或存储客户端。导入时校验对端实例、代次和属性。本机无法直接访问的私有盘由持盘方注册和执行 |
| `UnregisterBuffer(buffer)`、`UnregisterFile(file)` | 分别撤销该描述的准备工作或已取得的访问能力，遵循第 2.7 节的排空要求。两类资源独立注销 |

`FileSegment::RegisterFile(options, fileId)` 将资源加入段并分配 `FileID`。`Transport::RegisterFile(file)` 使用已有成员，不创建成员、不分配区间。一个成员的所有 `StorageExtent` 共用成员注册。两份文件共用同一块 HBM 时，注销其中一份文件不影响另一份文件或 HBM 的注册。

**导出。** 两个注册接口的 `exportData` 均为可选输出。远端导入或仅本地使用时省略。提供方需要发布时传入 `&exportData`，成功后覆盖写入供控制面分发的后端描述，无附加数据时写空字节串。已注册资源首次需要导出时可补取描述，复用原生登记。控制面按授权分发。若硬件凭据覆盖更大区域，跨隔离域时须使用受限凭据、受信代理或拒绝访问。

| 注册状态码 | 状态和后续动作 |
| --- | --- |
| `K_OK` | 本实例可使用该记录。重复注册同一记录保持幂等，只需一次对应的注销 |
| `K_NOT_READY` | 后端保留准备状态。TE 用原记录及相同导出要求重试，后端只推进原工作。放弃时调用对应的注销接口 |
| `K_TRY_AGAIN` | 本次未接管准备工作，TE 可在预算内退避重试 |
| 其他失败 | 回滚本次新增状态，已有可用记录不受影响。格式或类型不支持返回 `K_NOT_SUPPORTED`，失效返回 `K_NOT_FOUND`，越权返回 `K_NOT_AUTHORIZED`，参数非法返回 `K_INVALID` |

非成功返回时不得使用导出结果。后台准备不能持有 `exportData` 指针。撤销中的记录不再接受新的注册或提交。独立授权的撤销先停止相关新访问并满足必要的硬件撤权条件，不能直接注销仍被其他访问使用的物理登记。

### 2.5 Submit 逐项接管

`Operation.local` 和 `target` 均须已在本实例注册。`attemptId` 是 TE 为每次尝试分配的非零编号，该实例内不复用，重试时更换。偏移及长度遵循第 2.2 节。`timeoutUs` 是进入 `Submit` 时本步剩余的微秒预算，0 仅代表不限时。`allowHostStaging` 是 TE 根据部署要求派生的内部硬约束，`true` 表示允许额外主机中转。两端本身使用 DRAM 不等于发生额外中转。

TE 不派发已过期的操作。后端在入口按单调时钟记录预算，扣除内部排队、重连和等待额度所耗时间。缺少执行上下文时可在接管后异步准备，或在未接管时明确退回。原生派发前复核登记代次、权限、有效地址、方向、限制及剩余时间。接管后、原生派发前已过期，返回 `K_RPC_DEADLINE_EXCEEDED`、`UNCHANGED` 和 0 字节的终态。已派发的操作遵循第 2.6 节。

`Submit(ops, accepted)` 通过两层状态明确归属。`ops` 是非空操作列表，`accepted` 是本次调用覆盖填写的逐项结果，顺序与输入一致。

- **调用失败。** 只允许在接管任何项之前返回失败，例如空批次返回 `K_INVALID`。此时 `accepted` 为空，整批无访问、无在途工作、无完成事件。
- **调用成功。** `accepted.size() == ops.size()`。逐项检查 `accepted[i]`，即使所有项被拒绝，完整交付逐项结果也返回 `Status::OK()`。一旦接管任一项，必须填写所有结果，未接管项写明失败原因。禁止用整体错误覆盖已经接管的操作。

| `accepted[i]` 的状态码 | 后端承诺 | TE 行为 |
| --- | --- | --- |
| `K_OK` | 已受理，必须且只能通过 `Poll` 返回一次终态。同步完成的操作也遵守这一规则 | 保留关联注册和在途引用，禁止重复派发 |
| `K_TRY_AGAIN` | 暂无额度，未受理、无副作用、不会产生完成事件 | 在剩余预算内重新排队 |
| `K_NOT_SUPPORTED` | 当前组合或布局无法执行，未受理 | 在同一指定位置尝试其他合规路径 |
| `K_INVALID`、`K_NOT_AUTHORIZED`、`K_NOT_FOUND` | 未受理，参数越界、权限不足或找不到有效注册 | 停止该次尝试，禁止靠切换后端绕过授权或边界检查 |
| 其他错误 | 未受理，未访问数据且不会产生事件 | 按错误类型处理，实例停机时停止向其提交 |

除 `K_OK` 外，所有受理结果均须保证该项没有数据访问、没有保留异步工作且不会交付完成事件。一旦操作已交给设备或无法排除执行的可能，必须标为已受理。即使同批其他项失败，也不能把已提交的前缀退回给 TE。后端可以合并原生 I/O，但须为每个受理的编号独立报告结果。

### 2.6 Poll 交付终态

`Poll(maxCount, out)` 非阻塞地覆盖填写本次完成列表，`maxCount` 为正数。`out.size()` 是本次交付条数，最多为 `maxCount`，允许乱序。每条 `Completion` 用原 `attemptId` 对应一次受理，`status` 保留该项的执行结果及错误信息，`bytes` 和 `effect` 描述目的端变化。单项设备错误通过完成记录返回，`Poll` 本身仍返回 `Status::OK()`。

`Poll` 只交付访问已经结束的操作，无事件时成功返回空列表。`maxCount == 0` 返回 `K_INVALID`。轮询调用失败时 `out` 为空，尚未交付的结果仍由后端负责。实例故障时 TE 停止该实例的新提交并进行故障处理。后端不能因设备报错或收到取消就提前报告访问结束。

| `Completion` | 含义 |
| --- | --- |
| `K_OK`、`PREFIX`、`bytes == length` | 整个操作已完成，目的端满足约定的可见性，后端不再访问两端 |
| 非成功、`UNCHANGED`、`bytes == 0` | 确认目的范围未改变 |
| 非成功、`PREFIX` | 只写入了已知连续前缀，其余未改动。短读或短写按 `K_IO_ERROR` 返回，只有可安全重放时才可续传 |
| 非成功、`UNKNOWN` | 目的端影响范围不确定。`bytes` 仅计可确认的字节，不能据此认定前缀可用或重放写入 |

`bytes` 不得超过本次操作的 `length`，未确认任何字节时填 0。无法确认停止访问时保留在途状态。将多项合并成一个原生请求时，后端须保留编号映射。原生失败无法分辨各项影响时，分别按 `UNKNOWN` 报告。若需要精确的独立结果，选择更小的原生批次。可定位到某条连接的故障只隔离受影响的访问，无法推进整个实例时才报告实例级错误。

### 2.7 取消、注销与停机

| 接口 | 输入及行为 | 返回值和责任 |
| --- | --- | --- |
| `Cancel(attemptId)` | 仅尝试取消该次已受理的操作，重复调用不增加终态。禁止为取消一项而破坏其他请求 | `K_OK` 表示接收取消意图，仍等原操作的 `Poll`。不支持独立取消返回 `K_NOT_SUPPORTED`，未知或已交付编号返回 `K_NOT_FOUND`。已确认取消用 `K_RPC_CANCELLED`，与正常完成竞争时返回真实执行结果 |
| `UnregisterBuffer(buffer)` | 停止该记录的新访问，撤销准备或解除内存注册、导入引用。确认不再使用这份记录后才能清除关联 | 成功后不再访问该记录。共享的物理注册在最后一份引用离开后释放 |
| `UnregisterFile(file)` | 停止该成员的新访问，收尾准备工作及在途 I/O，按设备要求归还线程资源并释放该成员的后端引用 | 成功后不再使用该记录。不得删除文件、归还业务区间或注销无关缓冲 |
| `Quiesce()` | TE 停止新注册和提交后调用。后端停止接管，收尾待注册工作并排空已接管的操作。可重复调用 | 未排空或终态未取走时返回 `K_NOT_READY`，TE 继续 `Poll` 并重试。`K_OK` 后不再产生新访问或完成，TE 再按类型注销剩余记录并销毁实例。无法证明排空时保留引用并上报，禁止按成功卸载 |

TE 在注销前停止新引用并满足撤权条件。两类注销都使用注册时的原记录。仍在准备、访问、清理或有相关终态未取走时返回 `K_NOT_READY`，TE 保留记录并推进后重试。支持该类型但找不到登记时返回 `K_NOT_FOUND`。无法证明撤销安全时报告错误并隔离相关资源。

停止接管后，新注册和新提交项返回 `K_SHUTTING_DOWN`。停机过程中仍须支持 `Poll`、`Cancel` 和两类已实现的注销操作。TE 依据停止原因、原操作结果和时限形成公开状态。解除物理登记与业务空间归还分别执行，TE 不调用分配器归还业务空间。

## 3. 内存后端

| 环节 | 接入要求 |
| --- | --- |
| 能力 | 按源和目的的介质、设备、地址域、可达性及方向判断。单向能力不能推导出反向能力 |
| 本地注册 | 根据授权记录取得实际登记范围，注册或复用设备资源。较大的底层登记不能放宽逻辑边界 |
| 远端导入 | 保存对端授权描述和访问凭据，失效后停止新提交。连接可在多份登记之间复用，派发前校验其覆盖本次两端登记 |
| 执行 | 按 `BufferDesc.address + 操作偏移` 寻址。队列对、网卡、设备流和厂商事件由各后端管理 |
| 完成 | 本地发送完成不足以证明远端可见时，补充远端确认或设备同步后再交付成功 |

设备内存写入成功后，消费者按约定同步并随后提交的工作应能读取新数据。后端负责在交付终态前完成所需的设备同步或远端确认。并发运行且未参与同步的算子不在保证范围内。文件写入成功保证约定读路径可见，持久化由独立能力保证。

本地复制后端可只保存已验证地址。RDMA 后端可把内存注册和连接信息保存在同一实例的内部表中。两者都无需实现业务内存分配、直接访问映射、选路策略或副本管理。

## 4. SSD 后端

`Operation.target` 引用 `FileDesc` 时，`READ` 将选定成员的数据读到本地内存，`WRITE` 从本地内存写入该成员。后端使用已确认的段发布实例、成员、资源代次及本地文件或设备上下文。空间分配、业务版本发布和可选持久化独立处理。

### 4.1 位置换算

同一文件成员中的多份分配共用 `FileDesc`。授权从成员内 8 MiB 开始，读取其中偏移 64 KiB 处的 8 KiB，公开请求与本步 `Operation.targetOffset` 均为 `8 MiB + 64 KiB`。授权起点只参与校验。若 `baseOffset = 0`、逻辑块大小为 4 KiB，则起始 LBA 为 2064，块数为 2。若成员从底层设备 4 MiB 处开始，则加上这一次映射偏移后起始 LBA 为 3088。

对已登记的 GPU 缓冲，若实际注册基址为 G，`BufferDesc.address = G + 128 KiB`，`localOffset = 4 KiB`，则传给 cuFile 的基址仍为 G，缓冲偏移为 132 KiB。文件偏移单独计算。

### 4.2 原生接口适配

| 后端 | 文件注册和提交 | 完成与异常 |
| --- | --- | --- |
| [io_uring](https://man7.org/linux/man-pages/man3/io_uring_prep_read.3.html) | 引用本机 fd 或已登记文件索引，按字节偏移填 SQE，用 `user_data` 关联原操作 | 读取原操作 CQE 的 `res`。[取消请求](https://man7.org/linux/man-pages/man3/io_uring_prep_cancel.3.html)有独立结果，不能当作原操作完成。需处理短 I/O |
| [SPDK bdev](https://spdk.io/doc/bdev_pg.html) | 打开或引用设备描述符，执行时使用所属线程的 I/O channel。按选用的字节或块接口检查对齐，按需换算 LBA | [原生提交](https://spdk.io/doc/group__bdev__io__submit__functions.html)成功后由回调写入后端完成队列。若已向 TE 受理，后续即使原生提交失败也要交付终态。释放原生 I/O 对象后仍须保留可供 `Poll` 取走的结果 |
| [GDS / cuFile](https://docs.nvidia.com/gpudirect-storage/api-reference-guide/cufile-api-functional-specification.html) | 本机注册文件句柄，按需登记设备缓冲，分别传入文件偏移和缓冲区偏移 | 关联每项完成记录，检查实际完成字节和设备同步条件。不能用批次取消请求代替单项终态，也不能把兼容路径当成无主机中转 |

共享文件和远端块设备可由能直接打开它们的节点执行。远端私有盘在持盘方注册，发起方不得将对端的 fd 当作本地句柄。若存储后端只能读到 DRAM，TE 在后续阶段衔接网络或设备传输。文件空间管理、业务版本发布和可选持久化均在传输契约之外。

## 5. 接入验收

1. 只注册一个内存回环实现和一个文件实现，分别验证内存读写、同段不同文件同偏移、跨段相同成员号以及非零授权起点。
2. 同批三项分别返回 `K_OK`、`K_TRY_AGAIN` 和 `K_NOT_SUPPORTED`。只对后两项重新选择可行执行方式，首项只交付一次。重复或失效的尝试编号不得计入当前请求。
3. 验证完成乱序、短读、未知写入结果、取消后原操作成功、取消不受支持、单项超时与迟到完成。任何时候都不能提前注销仍被使用的资源。
4. 禁止主机中转时排除可能中转的后端和显式主机中转路径。仅支持文件到 DRAM 的后端可与设备拷贝后端组合，返回一个公开请求结果。
5. 验证启动失败、设备移除、轮询故障、未排空时的 `Quiesce` 和最终注销。后端销毁时不得遗留可访问调用方空间的工作。
6. 对同一组内存或文件描述变更偏移或长度，验证对齐、直达判断、分片后的尾片和派发前条件变化。两步均支持 DRAM 但无法共用一块缓冲时，禁止直接串联。
7. 慢注册期间其他请求仍能收取终态。重复注册保持幂等，放弃时可撤销。两个缓冲共享物理登记时可独立注销。资源注册成功后改变连接代次，验证旧连接不执行新访问。
8. 纯内存后端沿用文件接口默认实现。文件后端用一块 HBM 交替访问两个文件，验证一个文件注销或注册失败不影响其他记录。
9. 验证空批次整体拒绝、整批逐项拒绝、部分受理和轮询失败。复用输出容器时不遗留上次的结果，逐项受理错误和完成错误均保留原因。
