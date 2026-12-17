# BufferAllocator 与内存登记

`BufferAllocator` 用 `Allocate` 和 `Free` 统一本地内存的申请和归还。原生分配器向平台申请内存，`PooledBufferAllocator` 管理大块内存中的空闲范围。`FabricBufferAllocator` 支持按设备分配多个独立大块，宿主逐块登记后即可反复传输其中的对象。

- [分配与归还](详细设计.md#1-分配与归还)和[分配器组合](详细设计.md#2-分配器组合)说明如何选择原生分配或池化分配。
- [FabricMem 多设备分配](详细设计.md#3-fabricmem-多设备分配)用 16 设备示例说明多块分配、注册复用和退出顺序。
- [内存和 SSD 分配器与 TE 的协作](../transfer_engine/概要设计.md#45-与内存和-ssd-分配器协作)对照 `Buffer` 和 `Extent` 的登记、寻址与归还。
- [登记与回收](详细设计.md#4-登记与回收)和[内存发布](../segment/详细设计.md)说明传输期间的所有权与授权范围。
