# Segment 详细设计

`Segment` 是 DataFabric 对外发布的资源域概念，用 `SegmentID` 和 `SegmentInfo` 表示。本目录收敛 peer/storage locator、描述符、控制面、本地 buffer 注册关系和生命周期。

详细设计见 `详细设计.md`。

## 范围

- `p2p` 和 `embedded` 两种 peer 描述符来源
- `ip:port` 表示 DataFabric peer；`file://`、`obs://`、`s3://` 表示 storage backend，由对应 backend 解析后续内容
- `SegmentDesc`、`SegmentDescProvider` 和描述符导入
- `OpenSegment`、`CloseSegment`、`GetSegmentInfo`
- Segment 失效、刷新和重新打开
- Segment 与 TransferEngine、MemoryEngine、BufferManager 的边界

## 边界

- `SegmentService` 是 DataFabric 内部实现类，不是对外概念；`p2p` 不是 URI scheme，peer 使用内置 `PeerSegmentResolver`。
- 业务模块只持有 `SegmentID` 并读取 `SegmentInfo`，不接触描述符 blob。
- DataSystem 负责对象语义、版本、pin、副本选择和 Segment 名称生成。
