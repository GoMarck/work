# Buffer 与内存登记

`Buffer` 表示调用进程可用的一块有边界的 DRAM 或 HBM。应用或框架持有裸地址时，调用 `te.RegisterLocalMemory` 取得登记句柄。已有 `Buffer`（例如 ME 分配的缓冲）时，调用 `te.RegisterBuffer` 引用原记录。TE 只管理登记与传输，注销后由原所有者决定何时复用或释放内存。

- [详细设计](详细设计.md)说明两种登记方式、并发使用与注销条件。
- [内存发布](../segment/详细设计.md)说明如何允许其他进程访问。
- [MemoryEngine](../memory_engine/README.md)说明跨节点分配及直接访问。
- [公开接口](../transfer_engine/详细设计.md#1-公开接口)给出传输和结果查询方式。
