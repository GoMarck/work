# Allocator 设计

先读[概要设计](概要设计.md)。[典型使用场景](概要设计.md#3-典型使用场景)从 Worker 为对象申请空间讲起，[分配器与 TE 如何协作](概要设计.md#43-分配器与-te-如何协作)说明如何登记资源和交付位置，[归还与注销](概要设计.md#44-归还注销与异常处理)说明何时可以复用空间。

| 设计文档 | 重点内容 |
| --- | --- |
| [BufferAllocator 详细设计](BufferAllocator详细设计.md) | [内存分配与归还](BufferAllocator详细设计.md#1-分配与归还)、[原生与池化分配](BufferAllocator详细设计.md#2-分配器组合)、[FabricMem 多设备分配](BufferAllocator详细设计.md#3-fabricmem-多设备分配)、[登记与回收](BufferAllocator详细设计.md#4-登记与回收) |
| [StorageAllocator 详细设计](StorageAllocator详细设计.md) | [单节点多盘与命名空间](StorageAllocator详细设计.md#1-单节点的分配范围)、[位置换算](StorageAllocator详细设计.md#2-从分配位置到传输位置)、[KV Cache 与 Spill](StorageAllocator详细设计.md#3-kv-cache-与-spill)、[本机与远端回读](StorageAllocator详细设计.md#4-本机与远端回读) |
| [TransferEngine 概要设计](../transfer_engine/概要设计.md) | [段和传输请求](../transfer_engine/概要设计.md#43-核心概念与资源抽象)、[SDK 与 Worker 的 Set 和 Get](../transfer_engine/概要设计.md#48-datasystem-集成设计) |
