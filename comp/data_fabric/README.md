# DataFabric 设计

先看[总体设计第 1 章](概要设计.md#1-组件定位与职责边界)了解分配与传输的分工，再看 [TE 与两类分配器的协作](transfer_engine/概要设计.md#45-与内存和-ssd-分配器协作)。

## TransferEngine

首次阅读建议先看 [TE 的职责边界](transfer_engine/概要设计.md#21-顶层设计原则与职责边界)、[系统位置图](transfer_engine/概要设计.md#22-transferengine-在系统中的位置)和[内存探测、按需建链与单边读写时序](transfer_engine/概要设计.md#26-从内存探测到单边读写)。

- 使用 TE 时，先了解[段与请求](transfer_engine/概要设计.md#23-调用方如何描述一次传输)，再看[使用场景](transfer_engine/概要设计.md#3-典型使用场景)和[用户接口](transfer_engine/概要设计.md#4-transferengine-用户接口)。
- 在 DataSystem 中使用 TE，可看 [Set 与 Get 接入示例](transfer_engine/概要设计.md#6-datasystem-接入示例)，再对照[同一条 SSD 写请求的同机与跨机路径](transfer_engine/概要设计.md#63-set-写入-ssd)。
- 接入新协议时，先看[后端的异步执行方式](transfer_engine/概要设计.md#24-开发者如何接入传输后端)，再看 [Transport 设计与接入](transfer_engine/概要设计.md#52-transport-设计与接入)和 [UB 示例](transfer_engine/概要设计.md#ub-接入示例)。

| 文档 | 主要内容 |
| --- | --- |
| [概要设计](transfer_engine/概要设计.md) | 对照引入 TE 前后的业务流程，说明内存与 SSD 如何共用读写接口、不同协议如何通过 Transport 独立接入 |
| [详细设计](transfer_engine/详细设计.md) | 公开接口、执行流程、故障处理、Transport 契约、后端适配与验收标准 |

常用章节　[内存与 SSD 分配器](transfer_engine/概要设计.md#45-与内存和-ssd-分配器协作) · [传输流程](transfer_engine/概要设计.md#51-业务请求与后端操作) · [C++ 声明](transfer_engine/详细设计.md#11-transferengine-公开声明) · [Python 绑定](transfer_engine/详细设计.md#12-python-绑定) · [Transport 契约](transfer_engine/详细设计.md#5-transport-接口契约) · [SSD](transfer_engine/详细设计.md#62-ssd-与块设备) · [UB](transfer_engine/详细设计.md#64-ub-与-urma) · [HIXL](transfer_engine/详细设计.md#65-hixl)

## 系统架构与其他模块

`BufferAllocator` 交付内存 `Buffer`，`StorageAllocator` 交付存储区间 `Extent`。宿主向 TE 登记资源并保持分配有效。TE 解析位置、选择路径并报告传输结果。DataSystem 负责跨节点容量调度和数据放置。

- [BufferAllocator 设计](buffer/详细设计.md)说明原生分配、池化分配和归还条件。[FabricMem 多设备示例](buffer/详细设计.md#3-fabricmem-多设备分配)说明如何按设备分块并复用注册。
- [DataFabric 总体设计](概要设计.md)说明本地分配、传输与 DataSystem 的协作。
- [Segment 的发布与访问](segment/详细设计.md)说明如何按 `ip:port` 打开同一提供方的段，以及如何区分通过对端访问和直接访问存储的路径。
- [MemoryEngine](memory_engine/README.md)简述后续跨节点分配与直接访问的边界。
- [StorageAllocator 与 SSD 空间管理](storage/详细设计.md)说明单节点多盘管理、NVMe 命名空间和[从分配位置到传输位置的换算](storage/详细设计.md#2-从分配位置到传输位置)。
- [待讨论问题](待讨论问题.md)列出需要进一步评审的议题。

文档描述目标设计。首期交付范围和需要在目标硬件上验证的能力见[验收标准](transfer_engine/详细设计.md#7-验收标准)。
