# UB 与 HIXL 适配

本文面向实现 [Transport 接口契约](Transport接口契约.md)的开发者。示例取自 `yuanrong-datasystem` 的 `4cef6cf78`，源码路径相对该仓库根目录。下文给出接入方式及需要改造的边界。原生接口、线程池和控制通道均留在各自后端。

## 1. 从一笔远端读取开始

节点 B 从 A 已发布的 DRAM 读取 64 KiB。UB 示例读入 B 的 DRAM，HIXL 示例读入 B 的 Ascend HBM。两者使用相同的公开 `READ` 和内部参数。实际选路还须验证内存来源、设备和传输方向。

| 位置 | 绑定编号 | 授权起点 | 授权长度 | 本次相对偏移 | 实际地址 |
| --- | --- | --- | --- | --- | --- |
| A 的远端源 | 11 | `0x10020000` | 256 KiB | 32 KiB | `0x10028000` |
| B 的本地目的 | 22 | `0x20000000` | 128 KiB | 4 KiB | `0x20001000` |

A 的物理登记从 `0x10000000` 开始。A 的提供方先对获准发布的端点调用 `Bind(ep, &exportData)`，通过控制通道把后端描述连同身份和权限交给 B。表中的 11 和 22 均由 B 的运行时分配，A 不需要使用相同编号。

B 的 TE 按下列顺序执行。示例假设两端尚未在选定后端绑定，设备允许一次操作传输 64 KiB。

```text
Query(src, 32768, dst, 4096, 65536, &limits)
Bind(src, nullptr)                 导入 A 的描述
Bind(dst, nullptr)                 引用 B 的本地登记
Query(src, 32768, dst, 4096, 65536, &limits)   复核最终区间
Submit(&op, 1, &accepted)           op = {71, 11, 22, 32768, 4096, 65536, 5000, false}
Poll(out, capacity, &count)         成功时交付 {71, K_OK, 65536, PREFIX}
```

`71` 是本次尝试编号，`5000` 是下发时剩余的微秒数，`false` 表示禁止额外主机中转。若初查已能确定能力且区间和条件未变，TE 可复用查询结果。`Bind` 返回 `K_NOT_READY` 时继续推进其他操作，稍后重试同一编号。命中有效绑定时直接复用。即使两端已绑定，执行时仍须检查连接是否覆盖当前登记。

### 1.1 地址和方向换算

下列 C++17 辅助函数位于适配器内部，两个后端均可采用。调用方先按 `op.src` 和 `op.dst` 取得仍然有效的绑定，并验证描述、设备及授权版本。函数将按数据流排序的源和目的转换为原生接口所用的本地和远端地址。

```cpp
namespace datasystem::transfer::backend {
StatusCode MapPeerMemory(const Endpoint &src, const Endpoint &dst,
                         const Operation &op, bool &read,
                         uint64_t &localAddr, uint64_t &remoteAddr)
{
    if (src.id != op.src || dst.id != op.dst || op.length == 0) {
        return K_INVALID;
    }
    if (!src.readable || !dst.writable) {
        return K_NOT_AUTHORIZED;
    }
    const auto *s = std::get_if<Memory>(&src.resource);
    const auto *d = std::get_if<Memory>(&dst.resource);
    if (!s || !d || src.local == dst.local) {
        return K_NOT_SUPPORTED;
    }
    auto fits = [&](const Endpoint &ep, uint64_t base, uint64_t offset) {
        return offset <= ep.length && op.length <= ep.length - offset &&
               offset <= UINT64_MAX - base &&
               op.length - 1 <= UINT64_MAX - (base + offset);
    };
    if (!fits(src, s->address, op.srcOffset) ||
        !fits(dst, d->address, op.dstOffset)) {
        return K_INVALID;
    }
    const auto from = s->address + op.srcOffset;
    const auto to = d->address + op.dstOffset;
    read = dst.local;
    localAddr = read ? to : from;
    remoteAddr = read ? from : to;
    return K_OK;
}
} // namespace datasystem::transfer::backend
```

只有返回 `K_OK` 时三个输出才有效。实际派发还须检查原生地址和长度字段宽度。若 B 从相同本地位置写回 A，须先获得本地读和远端写授权，交换源、目的及偏移后得到 `WRITE`。对于由 A 主动推送到 B 的读盘回填，即使用户在 B 发起 `READ`，A 上的网络步骤也是 `WRITE`。

## 2. UB / URMA

接入点为 `src/datasystem/common/rdma/urma_manager.{h,cpp}`、`urma_resource.{h,cpp}` 和 `urma_send_lane.h`。`src/datasystem/client/object_cache/transport/data_plane/ub_transporter.cpp` 中的对象请求、大小协商、RPC 和重试仍由 DataSystem 处理。

### 2.1 接口映射

| 接口 | 可复用的源码 | 适配器职责 |
| --- | --- | --- |
| `Start` | `UrmaManager::Init`、`UrmaResource` | 接入已有管理器或初始化独立实例，记录谁负责停机。一个 JFC 只由一个进度机制消费 |
| `Query` | 设备能力、实际登记记录、`GetMaxReadSize` 和 `GetMaxWriteSize` | 本例只接受一端本地、一端远端的可达内存。检查目标权限、设备可访问性、长度和地址。若每个操作只投递一条 WR，以原生上限限制 `maxBytes`。支持内部分拆时返回可完整跟踪的操作上限 |
| 本地 `Bind` | `RegisterSegment`、`GetOrRegisterSegment`、`GetSegmentInfo` | 按实际登记区复用本地段，保存授权起点与范围。发布时仅导出获准的段描述和对端识别信息。登记区较大时先验证隔离条件 |
| 远端 `Bind` | `ImportRemoteJetty`、`ImportRemoteInfo`、`GetRemoteSeg` | 保存对端实例、段基址、授权和导入描述。按需完成握手、导入目标 Jetty 和远端段。若导入依赖连接，留到后端工作线程执行 |
| `Submit` | `UrmaRead`、`UrmaWritePayloadImpl`、`AcquireSendLaneFromConnection`、`PostJettyRw` | 获取有效连接和发送通道，按设备上限拆分，创建事件，携带每条 WR 独立的 `user_ctx`，投递读或写。保留通道、段和尝试之间的对应关系 |
| `Poll` | `CheckCompletionRecordStatus`、`CheckAndNotify`、`UrmaEvent` | 由现有完成处理逻辑通知适配器，按原生事件编号归并，取走已结束操作的终态。进度线程不得逐项调用阻塞的 `WaitToFinish` |
| `Cancel / Unbind / Quiesce` | 通道租约、在途事件、迟到完成通知和 Jetty 回收逻辑 | 未投递项可取消。已投递且无法单独停止时返回 `K_NOT_SUPPORTED`。排空全部相关 WR 后解除逻辑引用，保留其他访问共用的连接及段 |

### 2.2 将地址传给现有读写接口

本例读取时 `MapPeerMemory` 得到 `localAddr = 0x20001000`、`remoteAddr = 0x10028000`。若沿用 `UrmaRead`，按以下方式构造参数。

| 参数 | 填法 |
| --- | --- |
| `urmaInfo.seg_va` | 远端实际导入段的起点 `0x10000000` |
| `urmaInfo.seg_data_offset` | `remoteAddr - seg_va = 0x28000`，已包含授权起点与操作偏移 |
| `localSegAddress / localSegSize` | 本地登记记录中的实际基址和长度，须覆盖本次本地访问 |
| `localObjectAddress / metaDataSize` | `localAddr` 和 0。TE 的地址已经指向净数据 |
| `dataSize / keys` | 65536 和接收原生事件编号的容器。记录每个编号对应的尝试和子区间 |

写入时沿用 `UrmaWritePayload` 的普通内存分支，传入上面已换算的地址，`readOffset = 0`、`metaDataSize = 0`、`readSize = op.length`、`blocking = false`。现有实现会把 `readOffset` 加到两端，不能再传一次 `op.srcOffset`。端口和芯片选择保留在 UB 内部。优先抽取接受两个净数据地址的投递函数，避免将对象元数据和协议消息引入 TE。

### 2.3 需要改造的失败路径

现有读写循环在部分投递失败时可能进入 `cleanupSubmittedEvents`，等待提交过的事件并清空容器。只看最终返回值或空的 `keys` 无法判断是否发生过访问。适配器须在投递前建立 `user_ctx → (attemptId, 子区间, 通道代次)` 对应关系，并在失败清理前记录已接管的 WR，或在后端工作线程内实现等价的完整收尾。

假设 64 KiB 被拆成两条 32 KiB 的 WR。第一条已提交，第二条被明确拒绝。此时 `accepted[0] = K_OK`，TE 不重放第 71 项。若第一条随后成功且确认其余范围未改变，交付 `{71, K_URMA_ERROR, 32768, PREFIX}`。若无法判断写入范围，确认访问结束后报告 `UNKNOWN`。若仍可能有迟到访问，继续保留绑定和通道。`URMA_CR_WR_FLUSH_ERR_DONE` 是 Jetty 生命周期事件，不能以其 `user_ctx` 完成某一条业务操作。

## 3. HIXL

远端 Host 与本地 Ascend Device 示例复用 `src/datasystem/common/transfer/hixl/` 下的 `hixl_transport.cpp` 和 `hixl_transfer_executor.{h,cpp}`。`src/datasystem/common/rdma/npu/hixl_plugin_api.h` 定义底层插件接口。本例使用工作线程执行同步原生传输，对 TE 提供异步提交。设备间读取另可参考 `transfer_engine/src/internal/backend/ascend/ascend_backend.cpp` 中的 `RegisterLocalMemory` 和 `TransferSyncRead`，该读接口不能直接推导出写能力。

### 3.1 接口映射

| 接口 | 可复用的源码 | 适配器职责 |
| --- | --- | --- |
| `Start` | `HixlTransport::Init`、`HixlTransferExecutor::InitEngine` | 准备设备上下文、引擎、工作队列和完成队列，确定 FabricMem 或 BufferPool 模式 |
| `Query` | `HixlOptions`、登记表、对端描述 | 检查本地设备、内存来源、执行角色、模式、方向和实际范围。区分主机与设备内存的访问条件。无法保证直达时保留 `mayStageInHost = true` |
| 本地 `Bind` | `RegisterMemory`、`RegisterRegion`、`Covers`、`GetLocalEndpoint` | 优先复用已登记的实际范围。按照角色和模式处理登记，部分组合无需显式注册。按授权发布端点和登记代次。禁止为每个 KV 子区间重复注册大块内存 |
| 远端 `Bind` | `HixlTransferTask.endpoint`、`registrationEpoch` | 保存对端引擎、实例和所需登记代次。建立逻辑引用后可返回成功，实际建链由执行器处理 |
| `Submit` | `HixlTransport::Submit`、`HixlTransferExecutor::Execute` | 采用有界、非阻塞的任务入队。工作线程绑定设备，执行 `CheckAndConnect`，必要时通过 `RefreshConnection` 更新连接，随后执行 `TransferSync` 或 `TransferBufferPool` |
| `Poll` | `HixlTransferResult.status`、`safeToRelease` | 仅处理已就绪结果，检查访问是否结束及目标可见性。执行失败和访问仍未结束分别处理 |
| `Cancel / Unbind / Quiesce` | `UnregisterMemory`、`IsQuarantined`、`Shutdown` | 单项取消不得断开共享连接。解除登记和等待工作线程退出放在后台。访问仍不确定时隔离相关资源并报告故障 |

### 3.2 构造任务与管理连接

本例在 B 构造一项 `HixlTransferTask`。

| 字段 | 值及来源 |
| --- | --- |
| `op` | `HixlOp::Read`。反向传输使用 `HixlOp::Write` |
| `endpoint` | A 经认证的 HIXL 引擎标识，不能用本地 `BindingId` 替代 |
| `segments` | 一条 `DsHixlTransferDesc{0x20001000, 0x10028000, 65536}`。读写都按本地、远端、长度的顺序填入 |
| `deadline` | 在接管时根据 `timeoutUs` 和单调时钟计算。不限时使用单独分支，有限值做饱和换算。按 SDK 单位向上取整并限制原生整数宽度，派发前再次检查是否过期 |
| `registrationEpoch` | A 发布这段内存所需的物理登记代次。另行校验对端实例及本地登记状态，重启后不能只比较数字大小 |

假设连接已同步到代次 7，新端点要求代次 8。`CheckAndConnect` 发现旧连接未覆盖新增登记，`RefreshConnection` 等待旧传输退出后刷新连接。执行时持有共享访问权直至对应访问结束。若只在已登记区域内给另一个 KV 块授权，逻辑编号改变，物理登记代次可以保持不变。支持元数据重同步的实现也可在后端内完成相同检查。

### 3.3 需要改造的排队和收尾路径

1. 现有 `HixlTransport::Submit` 通过 `available_.wait_until` 等待名额。适配器应增加立即尝试入队的内部入口，或由有界工作队列隔离该等待。队列满且尚未接管时返回 `K_TRY_AGAIN`。成功接管后立即返回 `K_OK`，即使稍后建链失败也必须交付一次终态。
2. 在线程池里执行 `Execute`。可通过完成队列或只读取已就绪的 future 推进。不能在 TE 的 `Poll` 中调用会等待全部 future 的 `ConsumeBatches`。多项合并须兼容对端、方向、模式、登记代次、时间预算和取消要求。首个实现可按一次尝试一个原生任务接入。
3. `status` 成功、`safeToRelease` 为真且满足可见性时，交付足量成功。若明确在派发前失败，交付失败及 `UNCHANGED`。若 `safeToRelease` 为假，继续持有两端引用。现有隔离标记只阻止后续工作，适配器还需提供原生访问已停止的证据。无法取得证据时保持在途并上报，不能据此交付终态或自动归还内存。
4. 若改用原生 `TransferAsync`，按原生请求保存尝试编号列表。部分版本即使调用返回错误仍可能有在途传输，且句柄不能查询。此时先接管有执行可能的项，再按引擎模式清理和确认访问结束。参见 [HIXL 9.2 接口声明](https://gitcode.com/cann/hixl/blob/c6378eabd705dd6b1bd1260fcd19d112b2821fb5/include/hixl/hixl.h#L135-L149)。

## 4. 接入验收

| 用例 | 必须观察到的结果 |
| --- | --- |
| 非零授权起点、两端偏移不同，读写各一次 | UB 与 HIXL 得到相同的本地和远端地址，只有方向变化。越界、整数溢出和权限错误均不触发原生提交 |
| 一个后端慢绑定，另一个已受理操作完成 | 能持续收取已有结果，撤销准备不会遗留登记或凭据 |
| UB 拆分后部分投递失败、乱序或迟到完成 | 每项只接管一次、交付一次，已提交部分不会被重放。旧事件不命中新通道，生命周期事件不计作数据完成 |
| HIXL 共用登记、新增登记、对端重启 | 授权子区间可复用原有登记。新增物理登记按需刷新。新实例不复用旧连接 |
| HIXL 无可用名额、已入队后超时、结果不安全 | 分别验证未接管退避、未派发失败、隔离并继续跟踪。无一情况提前解除 DMA 引用 |
| 禁止主机中转后执行条件发生变化 | 原生派发前拒绝不合规路径。只对已确定未执行且可重试的操作改路 |

UB 原生机制可查阅 [openEuler URMA API 指南](https://docs.openeuler.org/zh/docs/24.03_LTS_SP4/unifiedbus/unifiedbus/urma/URMA%20API%20Guide.ch.html)。在目标机上应另行验证方向能力、设备可见性、超时后的排空证据和性能。
