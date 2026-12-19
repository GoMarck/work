# 段的发布与访问

每个 TransferEngine 实例对外提供一个 Segment。`RegisterMemory` 和 `RegisterStorage` 将不同资源自动纳入同一个段。访问方使用提供方的控制地址 `ip:port` 调用 `OpenSegment`，取得仅在本实例内有效的 `SegmentID`。

- [段的发布、寻址与访问](详细设计.md)说明内存和存储如何共享一个段句柄，以及如何按范围授权、撤销和刷新。
- [混合批量传输](../transfer_engine/详细设计.md#14-批量传输)展示同一次提交如何读写不同成员。
- [存储位置换算](../storage/详细设计.md#2-从分配位置到传输位置)说明持盘方如何将 `Extent` 解析为可访问的位置。
