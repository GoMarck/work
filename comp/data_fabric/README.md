# DataFabric 设计

DataFabric 为 DRAM、HBM 和 SSD 提供数据搬运能力，并支持跨节点内存分配与共享。调用方已有目标地址时，使用 TransferEngine 将数据送到指定位置。调用方需要新内存或希望直接访问已有内存时，使用 MemoryEngine。

## 推荐阅读顺序

| 顺序 | 文档 | 阅读重点 |
| --- | --- | --- |
| 1 | [概要设计](概要设计.md) 第 1、2 章 | 从一次 KV 读取出发，理解宿主、两个引擎与后端的职责 |
| 2 | [公开接口设计](P0_API设计.md) 第 1～4 章 | 对照 C++ 和 Python 示例，理解读写方向、同步与异步提交、结果和缓冲区复用 |
| 3 | [FileSegment 与 SSD 空间管理](storage/详细设计.md) 和概要第 3、4 章 | 跟踪同一份 SSD 数据如何由本机和远端读到 HBM，区分选副本与选路径 |
| 4 | [Buffer 与分配器](buffer/详细设计.md)、[内存发布](segment/详细设计.md)、[MemoryEngine](memory_engine/README.md) | 区分注册、分配、发布、直接访问和回收。结合概要第 5 章阅读设备限制 |
| 5 | [TransferEngine](transfer_engine/详细设计.md)、[Transport 接口契约](transfer_engine/Transport接口契约.md)、[UB 与 HIXL 适配](transfer_engine/UB与HIXL适配.md)和概要第 6、7 章 | 对照后端装配、内存与文件注册、逐项提交、取消、完成和排空 |
| 6 | [概要设计](概要设计.md) 第 8～10 章及附录 | 核对独立部署、DataSystem 接入、容量估算与验收指标 |

评审 SSD 接口时，先读[存储设计](storage/详细设计.md)第 1～3 章，再对照[公开接口](P0_API设计.md)第 2、5 章和[概要](概要设计.md)第 3.4 节。其他议题见[待讨论问题](待讨论问题.md)。实现具体后端时可直接跳到对应专题。

## 设计边界

- 内存由 `Buffer` 表示，`MemorySegment` 组织需要一起发布的内存范围。应用可以直接注册自己的 DRAM 或 HBM。
- `FileSegment` 组织文件和块设备，`FileID` 选择成员。DataSystem 负责 SSD 池化、放置和跨节点协调。持有分配权的提供方在指定 `File` 内分配和回收 `StorageExtent`，供 KV Cache 和 Spill 共用。
- 每个普通搬运请求至少有一端是本地可用内存。`READ` 读入本地地址，`WRITE` 从本地地址写出。两种介质均通过 `TransferSync` 或 `TransferAsync` 提交。TE 报告传输完成、可见性和访问结束，分配方负责空间回收。持久化是独立可选能力。
- MemoryEngine 负责跨节点内存分配与直接访问。注册内存、对外发布和允许引擎分配容量分别授权。
- 共享登记表记录身份、访问权限和未结束的使用。一次等待超时不能证明后端已停止访问。

## 文档范围

概要描述目标架构，公开接口设计说明 P0 的接口与验收范围，各模块文档给出实现约束。存储后端、设备直达和跨节点直接访存需要按平台验证。文档中的示例用于设计评审，不代表已经发布的 SDK 能力。
