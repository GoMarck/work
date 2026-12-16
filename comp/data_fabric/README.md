# DataFabric 设计

DataFabric 包含两个可独立使用的引擎。需要把数据搬到指定的 DRAM、HBM 或 SSD 时，直接创建 `TransferEngine`。需要跨节点分配内存或直接访问共享页时，直接使用 `MemoryEngine`。两者可以通过同一个 `Buffer` 协作。

- **只做传输**　从 [调用示例](P0_API设计.md) 开始。TE 可登记已有地址、分配本地传输内存和接入文件段。
- **只用全局内存**　从 [MemoryEngine](memory_engine/README.md) 开始。申请和归还内存、借用视图均不要求启动 TE。
- **共用内存**　先看 [Buffer 的归属与登记](buffer/详细设计.md)，再看[概要设计](概要设计.md)第 1.3、7.2 节。TE 解除登记后，原所有者还要确认其他访问结束才能回收。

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
- 各引擎管理自身的访问记录。共用同一分配时，通过 `Buffer` 内部状态跟踪占用。一次等待超时不能证明后端已停止访问。

## 文档范围

概要描述目标架构，公开接口设计说明 P0 的接口与验收范围，各模块文档给出实现约束。存储后端、设备直达和跨节点直接访存需要按平台验证。文档中的示例用于设计评审，不代表已经发布的 SDK 能力。
