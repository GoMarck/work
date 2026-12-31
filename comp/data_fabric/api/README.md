# TransferEngine v2 接口源码

本目录对应 `yuanrong-datasystem/` 根目录。实现时按这里的相对路径落位。例如 [transfer_engine.h](include/datasystem/transfer_engine.h) 对应 `yuanrong-datasystem/include/datasystem/transfer_engine.h`。`api/` 只在设计仓中使用。

**以源码声明核对签名，以详细设计核对行为。** 用户可见的类型、字段顺序、默认实参、重载、所有权和返回类型以这里的声明为准。变更时同时更新概要设计、详细设计中的摘录及验证用例。内部头文件固定模块间调用边界，私有记录、队列、设备句柄和线程实现由模块维护。这些文件供设计评审和编译检查，包含插件导出与工厂的可编译模板，尚不包含生产加载器实现、生成的插件索引或原生扩展二进制。

### 头文件规范

- 保护宏由完整包含路径转换为大写，`/` 和 `.` 替换为 `_`。例如 `datasystem/plugin/plugin_loader.h` 使用 `#ifndef DATASYSTEM_PLUGIN_PLUGIN_LOADER_H`、`#define DATASYSTEM_PLUGIN_PLUGIN_LOADER_H` 和 `#endif  // DATASYSTEM_PLUGIN_PLUGIN_LOADER_H`。
- 按 [Google C++ 头文件包含顺序](https://google.github.io/styleguide/cppguide.html#Names_and_Order_of_Includes) 分组。实现文件或针对单个头文件的测试先包含对应头文件，随后依次为 C 系统头文件、C++ 标准库、其他库、本仓库头文件。组间空一行，组内按路径字母顺序排列，省略空组。每个文件直接包含自身所用声明。
- 标准库和系统头文件使用尖括号。第三方库遵循其包含约定。仓内头文件一律使用双引号，路径从 `datasystem/` 开始。新旧版本的包含顺序兼容测试单独保留两种条件分支。
- 普通必填对象通过引用传递，只读入参加 `const`，出参置于末尾。原始内存地址、可省略的输出、可缺失的借用结果和动态库 ABI 可使用指针，并在接口旁说明其含义与有效期。所有权转移继续使用智能指针。

| 类型 | 源码位置 | 包含示例 |
| --- | --- | --- |
| 公开 | `include/datasystem/status.h` | `#include "datasystem/status.h"` |
| 内部 | `plugin/plugin_export.h` | `#include "datasystem/plugin/plugin_export.h"` |
| 内部 | `allocator/factory.h` | `#include "datasystem/allocator/factory.h"` |
| 内部 | `transfer_engine/transport/transport.h` | `#include "datasystem/transfer_engine/transport/transport.h"` |

内部路径由 [CMake 和 Bazel 的私有包含路径](../transfer_engine/详细设计.md#94-cmake-与-bazel-构建约定)提供，公开安装目录保持不变。

### 接口注释规范

模块之间使用的内部接口和应用公开接口均须提供英文 Doxygen 块注释（`/** ... */`）。覆盖公开函数、构造与析构函数、回调、工厂、导出宏、虚函数、派生类覆写方法和供子类调用的 `protected` 接口。`private` 实现细节按需说明。

- `@brief` 说明职责和调用时机。用 `@tparam` 说明模板参数，用 `@param[in]`、`@param[out]`、`@param[in,out]` 逐项注明参数方向、有效范围和借用期限。
- 非 `void` 接口用 `@return` 说明结果、失败条件和输出何时有效。异步接口区分受理、完成和允许回收资源的时机。
- 基类说明实现者必须满足的约束和可选操作的默认行为。派生类注明自身行为并关联基类契约。`protected` 接口说明可在哪些阶段调用以及引用何时失效。
- 字段或枚举值的简短说明可使用 `/**< ... */`。设计文档引用同一声明时同步更新注释，示例见[详细设计模板](../详细设计模板.md)。

## 1. 用户入口

| 主仓文件 | 接口与约束 |
| --- | --- |
| [include/datasystem/transfer_engine.h](include/datasystem/transfer_engine.h) | `datasystem::v2::TransferEngine`、配置与回调、请求、结果、批次句柄和指标。行为见 [TE 详细设计](../transfer_engine/详细设计.md#transferengine-公开声明) |
| [include/datasystem/resource_desc.h](include/datasystem/resource_desc.h) | Allocator 维护的 `MemoryDesc`、`StorageDesc` 与 `Location`。TE 直接使用同一组类型 |
| [include/datasystem/buffer_allocator.h](include/datasystem/buffer_allocator.h) | `BufferAllocator` 返回可直接提交的指针。使用 [Describe](../allocator/BufferAllocator详细设计.md) 描述登记大块 |
| [include/datasystem/storage_allocator.h](include/datasystem/storage_allocator.h) | `StorageAllocator` 返回位置及范围，调用方保存原分配用于归还。见 [StorageAllocator](../allocator/StorageAllocator详细设计.md) |
| [include/datasystem/status.h](include/datasystem/status.h) | 转引主仓 `"datasystem/utils/status.h"`。独立源码包和安装包携带这份共享定义。新增状态码的集成要求见[安装布局](../transfer_engine/详细设计.md#公开头文件与安装布局) |
| [python/yr/datasystem/v2/__init__.py](python/yr/datasystem/v2/__init__.py) 和 [__init__.pyi](python/yr/datasystem/v2/__init__.pyi) | `from yr.datasystem.v2 import TransferEngine`。绑定代码在 `transfer_engine/bindings/`，扩展安装到同一 v2 子包 |

[新旧版本共存](../transfer_engine/详细设计.md#新旧版本共存)期间，主仓保持已有的 C++ 类型和 Python 导入不变。两套 API 分别使用匹配的库、实例和对端协议。

## 2. 主库与插件

下列头文件仅供匹配版本的源码构建。主库和插件使用同一套编译选项与接口版本。用户只需要上表中的公开头文件。

| 模块 | 源码 | 负责的交互 |
| --- | --- | --- |
| ControlPlane | [control_plane.h](transfer_engine/control_plane/control_plane.h) | 启动、获取段描述、停止接入和处理迟到响应 |
| SegmentManager | [segment_manager.h](transfer_engine/core/segment_manager.h) | 资源登记、快照、段引用和请求解析 |
| TransferExecutor | [transfer_executor.h](transfer_engine/core/transfer_executor.h)、[route.h](transfer_engine/core/route.h) | 受理、选路、进度推进与取消 |
| Platform | [platform.h](transfer_engine/platform/platform.h) | `PlatformFactory` 无参创建探测器，补全属性并生成 NUMA 提示 |
| Allocator 工厂 | [factory.h](allocator/factory.h) | 两类工厂按容量与 JSON 初始化插件，成功后交付独立实例。应用头文件不依赖插件框架 |
| 内存池实现 | [pool.h](allocator/buffer/pool.h)、[allocators.h](allocator/buffer/allocators.h) | 原生大块、分配区间与五个分配器插件。`DEVICE` 在创建阶段选择 Ascend 或 CUDA |
| Transport | [transport.h](transfer_engine/transport/transport.h) | 描述、工厂、批次访问器、异步提交、状态交付和排空。各参数的生命周期和并发规则见[扩展契约](../transfer_engine/Transport详细设计.md#54-transport-接口契约) |
| 内存后端 | [UB](transfer_engine/transport/ub/ub_transport.h)、[HIXL](transfer_engine/transport/hixl/hixl_transport.h)、[SHM](transfer_engine/transport/shm/shm_transport.h)、[TCP](transfer_engine/transport/tcp/tcp_transport.h) | 各自实现同一 Transport 接口，驱动与协议依赖留在各插件内 |
| Plugin | [plugin_loader.h](plugin/plugin_loader.h)、[plugin_export.h](plugin/plugin_export.h) | 发现记录、入口布局、导出宏、枚举、加载和创建模板。导出规则见[插件详细设计](../plugin/详细设计.md#开发者扩展接口) |

## 3. 验证

在本目录运行以下检查。`DS_ROOT` 指向包含现有 TE 和公共状态头文件的主仓。独立模式无需提供旧 TE 头文件搜索路径。检查时用临时目录模拟构建系统的内部包含路径。公开接口检查只使用公开搜索路径。

```sh
(
    set -eu
    private_include=$(mktemp -d)
    trap 'rm -rf "$private_include"' EXIT
    mkdir "$private_include/datasystem"
    for module in transfer_engine allocator plugin; do
        ln -s "$PWD/$module" "$private_include/datasystem/$module"
    done

    c++ -std=c++17 -Iinclude -I"$DS_ROOT/include" -fsyntax-only tests/ut/transfer_engine/public_api_test.cpp
    for order in TE_V1_FIRST TE_V1_LAST; do
        c++ -std=c++17 -Iinclude -I"$DS_ROOT/include" -I"$DS_ROOT/transfer_engine/include" \
            -D"$order" -fsyntax-only tests/ut/transfer_engine/public_api_test.cpp
    done

    c++ -std=c++17 -Iinclude -I"$private_include" -I"$DS_ROOT/include" \
        -fsyntax-only tests/ut/transfer_engine/module_api_test.cpp
    for kind in TRANSPORT PLATFORM BUFFER STORAGE; do
        c++ -std=c++17 -Iinclude -I"$private_include" -I"$DS_ROOT/include" -fsyntax-only \
            "-DDS_TEST_$kind" '-DDS_PLUGIN_BUILD_ID="contract-test"' tests/ut/plugin/plugin_api_test.cpp
    done

    for kind in PRIVATE SHM FABRIC ASCEND CUDA; do
        c++ -std=c++17 -Iinclude -I"$private_include" -I"$DS_ROOT/include" -fsyntax-only \
            "-DDS_TEST_$kind" '-DDS_PLUGIN_BUILD_ID="contract-test"' tests/ut/allocator/buffer_allocator_api_test.cpp
    done

    python3 -m pytest tests/python/transfer_engine/test_v2_api.py::test_v2_exports
)
```

[内存池接口检查](tests/ut/allocator/buffer_allocator_api_test.cpp)分别编译五个真实声明的导出入口，核对公开接口和各插件的初始化签名。[插件接口检查](tests/ut/plugin/plugin_api_test.cpp)用四个编译单元分别校验工厂、导出宏、记录偏移和创建签名。测试用的构建标识只用于编译检查。实际构建与加载验收见[同包二进制与失败验收](../plugin/详细设计.md#同包二进制与失败验收)。

[公开接口检查](tests/ut/transfer_engine/public_api_test.cpp)覆盖两个包含顺序和关键重载。[模块检查](tests/ut/transfer_engine/module_api_test.cpp)核对四个后端能否完整覆盖抽象接口。[Python 检查](tests/python/transfer_engine/test_v2_api.py)分别验证导出清单和实际导入顺序。`test_integrated_installation` 只在已安装两套原生扩展的主仓集成任务中运行。链接、导入、实例启停和双端读写还需要实现产物，验收范围见[兼容与诊断测试](../transfer_engine/详细设计.md#兼容与诊断测试)。
