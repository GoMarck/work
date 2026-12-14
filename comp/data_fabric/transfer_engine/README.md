# TransferEngine 详细设计

本目录收敛 TransferEngine 的详细设计。内部设计见 `详细设计.md`；P0 公开接口、状态模型和示例位于 `../P0_API设计.md` 的第 2、3、4、5 章。

## 范围

- `Request`、`TransferResult`、`TransferTaskStatus`、`TransferHandle`
- `TransferSync`、`TransferAsync`、`Wait`、`CancelTransfer`
- 状态机、超时、取消、`PENDING` 排空和缓冲区生命周期
- Transport 选路、切片、重试，以及 RDMA/HiXL/UB 的注册、提交、完成和取消接口

## 边界

- 不负责 buffer 分配、注册或释放。
- 不负责 Segment 生命周期和描述符控制面。
- 通过 `SegmentRef` / `LocalBufferRef` 只读 Segment 和本地注册关系，不直接依赖 `SegmentService`。
- 不提供 GVA、View 或 Lease；这些能力属于 MemoryEngine。
- `Request`、`TransferResult`、`TransferHandle` 是 TransferEngine 的输入/输出类型，不是 DataFabric 顶层概念。

## 文档

- `详细设计.md`：对象模型、提交流水线、状态机、Wait/Cancel 语义、Transport 扩展和 P0/P1/P2 交付。
