# MemoryEngine 的职责边界

规划中的 MemoryEngine（ME）与 [TransferEngine](../transfer_engine/概要设计.md#41-transferengine-在系统中的位置)（TE）同属引擎层。TE 通过 `Transport` 把数据复制到指定地址，ME 通过内存访问后端（暂称 `MemoryBackend`）为调用方提供已授权内存的访问视图。两个后端位于同一层。

**直接访问已有内存。** 平台支持映射时，ME 通过 `MemoryBackend` 建立映射。调用方归还视图后，ME 协调解除映射。解除映射只结束相应的访问关系，底层内存仍由原分配方管理。

**跨节点申请内存。** ME 可协调选择可达的内存提供方，由该节点的 [BufferAllocator](../allocator/BufferAllocator详细设计.md) 或框架分配器执行空间分配与回收。已登记或发布的内存不会自动成为可分配容量。

本地分配、池内复用和传输均无需创建 ME。同一范围有多个使用者时，宿主须等所有访问结束后才可归还分配。
