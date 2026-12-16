# TransferEngine

直接创建 `TransferEngine` 即可登记内存、分配本地传输缓冲和管理段。引擎负责在本地 DRAM 或 HBM 与选定的内存或存储范围之间搬运数据。`TransferSync` 和 `TransferAsync` 接收相同的请求列表，按原下标返回每项结果。异步调用使用 `Wait` 和 `CancelTransfer` 管理进度。

- [公开接口设计](../P0_API设计.md)给出 C++ 与 Python 类型、示例和状态语义。
- [执行与后端设计](详细设计.md)说明受理、选路、分片、完成和访问结束条件。
- [Transport 接口契约](Transport接口契约.md)说明如何用 `BufferDesc` 和 `FileDesc` 组装 `Operation`，并给出内存与文件注册接口、逐项受理规则和验收场景。
- [UB 与 HIXL 适配](UB与HIXL适配.md)跟踪同一笔远端读取在两个后端的参数换算、原生提交和故障收尾。
- [存储设计](../storage/详细设计.md)说明本机与远端 SSD 读入 HBM 的路径。
