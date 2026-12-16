# DataFabric 设计

## TransferEngine

应用开发者可以先看[使用场景](transfer_engine/概要设计.md#3-典型使用场景)和[用户接口](transfer_engine/概要设计.md#5-transferengine-用户接口)。接入新协议时，从 [Transport 设计与接入](transfer_engine/概要设计.md#42-transport-设计与接入)和 [UB 示例](transfer_engine/概要设计.md#ub-接入示例)开始。

| 文档 | 主要内容 |
| --- | --- |
| [概要设计](transfer_engine/概要设计.md) | 对照引入 TE 前后的业务流程，说明内存与 SSD 如何共用读写接口、不同协议如何通过 Transport 独立接入 |
| [详细设计](transfer_engine/详细设计.md) | 公开接口、执行流程、故障处理、Transport 契约、后端适配与验收标准 |

常用章节　[C++ 声明](transfer_engine/详细设计.md#附录-a-公开声明) · [Python 绑定](transfer_engine/详细设计.md#附录-b-python-绑定) · [Transport 契约](transfer_engine/详细设计.md#5-transport-接口契约) · [SSD](transfer_engine/详细设计.md#62-ssd-与块设备) · [UB](transfer_engine/详细设计.md#64-ub-与-urma) · [HIXL](transfer_engine/详细设计.md#65-hixl)

## 系统架构与其他模块

TransferEngine 负责登记已有内存并在指定位置之间传输数据。内存由应用、框架或 MemoryEngine 分配和回收。MemoryEngine 提供跨节点分配和直接访问。两者可独立使用，也可通过同一个 `Buffer` 协作。DataSystem 负责跨节点池化、容量调度与数据放置。

- [DataFabric 总体设计](概要设计.md)说明两个引擎的职责、部署方式及与 DataSystem 的协作。
- [MemoryEngine](memory_engine/README.md)说明全局内存分配、视图借用与归还。
- [Buffer](buffer/详细设计.md) 和[内存段](segment/详细设计.md)说明已有内存的登记、发布、注销与回收条件。
- [FileSegment 与 SSD 空间管理](storage/详细设计.md)说明文件成员、区间分配与归还的职责。
- [待讨论问题](待讨论问题.md)列出需要进一步评审的议题。

文档描述目标设计。首期交付范围和需要在目标硬件上验证的能力见[验收标准](transfer_engine/详细设计.md#7-验收标准)。
