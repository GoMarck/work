# MemoryEngine 详细设计

MemoryEngine 负责池化内存、GVA、View/Lease 和受控直接访问。P0 不展开公开接口，本目录用于后续详细设计。

## 首批场景

- EmbeddingTable 和 embedding cache
- KV cache 和 paged KV
- 模型权重共享
- 零拷贝推理 I/O
- host/device 统一内存池
- file-backed 大对象
- 多租户 View/Lease
- obmm/memfabric 类直接访问

## 边界

- 复用 Segment 和 BufferManager。
- 不直接操作 Transport。
- 不把 GVA、View 或 Lease 接口塞回 TransferEngine。
