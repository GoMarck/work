# Buffer 与本地分配

`Buffer` 表示调用进程可用的一块有边界的 DRAM 或 HBM。申请本地内存、注册应用已有内存和取得跨节点分配都使用同一种内存描述。TE 和 ME 可独立使用。已有 `Buffer` 由 `te.RegisterBuffer(buffer)` 接入传输，`te.UnregisterBuffer(buffer)` 解除本次登记，原分配方保留回收责任。

- [详细设计](详细设计.md)说明接入、分配器扩展和释放条件。
- [内存发布](../segment/详细设计.md)说明如何允许其他进程访问。
- [MemoryEngine](../memory_engine/README.md)说明跨节点分配及直接访问。
- [公开接口](../transfer_engine/详细设计.md#1-公开接口)给出传输和结果查询方式。
