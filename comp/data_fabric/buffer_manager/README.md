# BufferManager 详细设计

BufferManager 是资源层 facade，负责 host/device/file/disk buffer 的分配与释放，不负责传输、映射或 Segment 语义。详细设计见 `详细设计.md`。

## 范围

- `LocalBufferKind`、`BufferOptions`、`LocalBuffer`
- `BufferAllocator` 扩展点和 `BufferAllocatorRegistry`
- host/device/file/disk BufferAllocator 类型、location 和 NUMA 约束
- `DeviceRegistry` 和设备能力
- `Allocate -> Register -> Unregister -> Free` 生命周期
- embedded 模式下直接注册宿主已有 buffer

## 边界

- TransferEngine 只消费已注册 buffer，不直接依赖 BufferManager。
- MemoryEngine 通过 BufferManager 获得池化或映射所需的底层资源。
- BufferManager 不决定 Segment 语义，也不负责数据搬运。
