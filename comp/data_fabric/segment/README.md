# 段的发布与访问

每个 TransferEngine 实例对外提供一个 Segment。`RegisterMemory` 和 `RegisterStorage` 将不同资源自动纳入同一个段。访问方使用提供方的控制地址 `ip:port` 调用 `OpenSegment`，取得仅在本实例内有效的 `SegmentID`。

- [段的发布、寻址与访问](详细设计.md)说明如何按范围授权、撤销和刷新，以及如何在目标段内用 `Location.locId` 选择存储条目并校验 `member`。
- [混合批量传输](../transfer_engine/详细设计.md#批量传输)展示内存与 SSD 如何共用同一个 `SegmentID`。
- [SDK 写入 SSD](../transfer_engine/概要设计.md#set-写入-ssd)对照同机文件直写、NVMe-oF 直写和跨机代写。
- [存储位置换算](../allocator/StorageAllocator详细设计.md#从分配位置到传输位置)说明持盘方如何从 `Allocation` 交付 `Location` 和获准范围。
