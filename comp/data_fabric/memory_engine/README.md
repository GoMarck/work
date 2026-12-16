# MemoryEngine 的职责边界

MemoryEngine（ME）面向跨节点容量分配和已有内存的直接访问。后续可由 ME 选择可达的内存提供方，再由该节点的 [BufferAllocator](../buffer/详细设计.md) 或框架分配器取得本地空间。已登记或发布的内存不会自动成为可分配容量。

应用需要把数据搬到指定地址时，直接使用 [TransferEngine](../transfer_engine/概要设计.md)。若同一范围还被其他使用者直接访问，宿主须等所有访问结束后才可归还分配。本地分配、池内复用和传输均无需创建 ME。
