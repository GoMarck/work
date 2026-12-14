# DataFabric 设计目录

本目录收敛 DataFabric 顶层设计及其子模块详细设计。对外公开概念和 P0 API 见 `P0_API设计.md`，整体架构与 DataSystem 接入方案见 `概要设计.md`。

## 目录

| 路径 | 内容 |
| --- | --- |
| `P0_API设计.md` | DataFabric P0 对外 API（C++/Python），包含 Segment、TransferEngine、BufferManager 的公开契约 |
| `概要设计.md` | DataFabric 顶层架构、职责边界和 DataSystem 接入方案 |
| `figures/` | 架构图、生命周期图和远端读取示意图 |
| `transfer_engine/` | TransferEngine 详细设计：Request、TransferResult、TransferHandle、状态机、选路和 Transport 扩展 |
| `segment/` | Segment 详细设计：peer/storage locator、描述符、控制面、注册关系和生命周期 |
| `memory_engine/` | MemoryEngine 详细设计：池化、GVA、View/Lease 和直访场景 |
| `buffer_manager/` | BufferManager 详细设计：host/device/file/disk 分配、allocator 和设备能力 |

## 层次约定

- `DataFabric` 是唯一 composition root，负责装配各子模块。
- `Segment` 是对外资源域概念；Segment 管理实现位于 DataFabric 内部，不作为独立 service 暴露。
- `TransferEngine`、`MemoryEngine`、`BufferManager` 是 `DataFabric` 下的并列能力。
- `segmentName` 分两类：`ip:port` 是 p2p DataFabric peer；`file://`、`obs://`、`s3://` 是 storage backend，由对应 backend 解析后续内容。
- 只有真正的扩展点定义接口：`SegmentProtocol`、`SegmentDescProvider`、`Transport`、`Allocator`；其余内部协作使用具体类。
