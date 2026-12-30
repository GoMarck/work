# TransferEngine v2 接口源码

本目录对应 `yuanrong-datasystem/` 根目录。实现时按这里的相对路径落位。例如 [transfer_engine.h](include/datasystem/transfer_engine.h) 对应 `yuanrong-datasystem/include/datasystem/transfer_engine.h`。`api/` 只在设计仓中使用。

**以源码声明核对签名，以详细设计核对行为。** 用户可见的类型、字段顺序、默认实参、重载、所有权和返回类型以这里的声明为准。变更时同时更新概要设计、详细设计中的摘录及验证用例。内部头文件固定模块间调用边界，私有记录、队列、设备句柄和线程实现由模块维护。这些文件供设计评审和编译检查，尚不包含库实现、生成的插件索引或原生扩展二进制。

## 1. 用户入口

| 主仓文件 | 接口与约束 |
| --- | --- |
| [include/datasystem/transfer_engine.h](include/datasystem/transfer_engine.h) | `datasystem::v2::TransferEngine`、配置与回调、请求、结果、批次句柄和指标。行为见 [TE 详细设计](../transfer_engine/详细设计.md#transferengine-公开声明) |
| [include/datasystem/resource_desc.h](include/datasystem/resource_desc.h) | Allocator 维护的 `MemoryDesc`、`StorageDesc` 与 `Location`。TE 直接使用同一组类型 |
| [include/datasystem/buffer_allocator.h](include/datasystem/buffer_allocator.h) | `BufferAllocator` 返回可直接提交的指针。使用 [Describe](../allocator/BufferAllocator详细设计.md) 描述登记大块 |
| [include/datasystem/storage_allocator.h](include/datasystem/storage_allocator.h) | `StorageAllocator` 返回位置及范围，调用方保存原分配用于归还。见 [StorageAllocator](../allocator/StorageAllocator详细设计.md) |
| [include/datasystem/status.h](include/datasystem/status.h) | 转引主仓 `<datasystem/utils/status.h>`。独立源码包和安装包携带这份共享定义。新增状态码的集成要求见[安装布局](../transfer_engine/详细设计.md#公开头文件与安装布局) |
| [python/yr/datasystem/v2/__init__.py](python/yr/datasystem/v2/__init__.py) 和 [__init__.pyi](python/yr/datasystem/v2/__init__.pyi) | `from yr.datasystem.v2 import TransferEngine`。绑定代码在 `transfer_engine/bindings/`，扩展安装到同一 v2 子包 |

[新旧版本共存](../transfer_engine/详细设计.md#新旧版本共存)期间，主仓保持已有的 C++ 类型和 Python 导入不变。两套 API 分别使用匹配的库、实例和对端协议。

## 2. 主库与插件

下列头文件仅供匹配版本的源码构建。主库和插件使用同一套编译选项与接口版本。用户只需要上表中的公开头文件。

| 模块 | 源码 | 负责的交互 |
| --- | --- | --- |
| ControlPlane | [control_plane.h](transfer_engine/control_plane/control_plane.h) | 启动、获取段描述、停止接入和处理迟到响应 |
| SegmentManager | [segment_manager.h](transfer_engine/core/segment_manager.h) | 资源登记、快照、段引用和请求解析 |
| TransferExecutor | [transfer_executor.h](transfer_engine/core/transfer_executor.h)、[route.h](transfer_engine/core/route.h) | 受理、选路、进度推进与取消 |
| Platform | [platform.h](transfer_engine/platform/platform.h) | 补全属性并生成 NUMA 提示 |
| Transport | [transport.h](transfer_engine/transport/transport.h) | 描述、工厂、批次访问器、异步提交、状态交付和排空。各参数的生命周期和并发规则见[扩展契约](../transfer_engine/Transport详细设计.md#54-transport-接口契约) |
| 内存后端 | [UB](transfer_engine/transport/ub/ub_transport.h)、[HIXL](transfer_engine/transport/hixl/hixl_transport.h)、[SHM](transfer_engine/transport/shm/shm_transport.h)、[TCP](transfer_engine/transport/tcp/tcp_transport.h) | 各自实现同一 Transport 接口，驱动与协议依赖留在各插件内 |
| Plugin | [loader.h](plugin/loader.h) | 共用工厂、枚举和加载声明。导出规则见[插件详细设计](../plugin/详细设计.md#开发者扩展接口) |

## 3. 验证

在本目录运行以下检查。`DS_ROOT` 指向包含现有 TE 和公共状态头文件的主仓。独立模式无需提供旧 TE 头文件搜索路径。

```sh
c++ -std=c++17 -Iinclude -I"$DS_ROOT/include" -fsyntax-only tests/ut/transfer_engine/public_api_test.cpp
c++ -std=c++17 -Iinclude -I"$DS_ROOT/include" -I. -fsyntax-only tests/ut/transfer_engine/module_api_test.cpp
for order in TE_V1_FIRST TE_V1_LAST; do
    c++ -std=c++17 -Iinclude -I"$DS_ROOT/include" -I"$DS_ROOT/transfer_engine/include" \
        -D"$order" -fsyntax-only tests/ut/transfer_engine/public_api_test.cpp
done
python3 -m pytest tests/python/transfer_engine/test_v2_api.py::test_v2_exports
```

[公开接口检查](tests/ut/transfer_engine/public_api_test.cpp)覆盖两个包含顺序和关键重载。[模块检查](tests/ut/transfer_engine/module_api_test.cpp)核对四个后端能否完整覆盖抽象接口。[Python 检查](tests/python/transfer_engine/test_v2_api.py)分别验证导出清单和实际导入顺序。`test_integrated_installation` 只在已安装两套原生扩展的主仓集成任务中运行。链接、导入、实例启停和双端读写还需要实现产物，验收范围见[兼容与诊断测试](../transfer_engine/详细设计.md#兼容与诊断测试)。
