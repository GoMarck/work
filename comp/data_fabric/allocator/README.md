# Allocator 设计

先读[概要设计](概要设计.md)。[C++ 用户侧接口](概要设计.md#51-c-用户侧接口)列出两类分配器的公开声明。[创建示例](概要设计.md#52-接入变化)说明如何传入类型、容量和 JSON 字符串。[典型使用场景](概要设计.md#3-典型使用场景)从 Worker 为对象申请空间讲起，[分配器与 TE 如何协作](概要设计.md#43-分配器与-te-如何协作)说明如何登记资源和交付位置，[归还与注销](概要设计.md#44-归还注销与异常处理)说明何时可以复用空间。

两类 `Create` 在内部通过[共用插件加载框架](../plugin/详细设计.md#uc3-探测外部内存与创建分配器)选择实现。`PRIVATE_MEMORY`、`SHARED_MEMORY` 和本地存储可单独创建。SDK 的私有通信池与 Worker 的共享池分别按[主机内存布局](BufferAllocator详细设计.md#主机内存布局)设置分配区间和 NUMA 策略。当前 DataSystem 的 `HccsFabricMem` 冷启动由 Worker 先完成[启用 FabricMem 的 HIXL 初始化](BufferAllocator详细设计.md#按设备创建独立大块)。

| 设计文档 | 重点内容 |
| --- | --- |
| [BufferAllocator 详细设计](BufferAllocator详细设计.md) | [单实例建池](BufferAllocator详细设计.md#单实例建池)、[jemalloc 分配与归还](BufferAllocator详细设计.md#分配与归还)、[FabricMem 多设备分配](BufferAllocator详细设计.md#fabricmem-多设备分配)、[登记与回收](BufferAllocator详细设计.md#登记与回收) |
| [StorageAllocator 详细设计](StorageAllocator详细设计.md) | [单节点多盘与命名空间](StorageAllocator详细设计.md#单节点的分配范围)、[容量与登记](StorageAllocator详细设计.md#创建实例与登记)、[位置换算](StorageAllocator详细设计.md#从分配位置到传输位置)、[KV Cache 与 Spill](StorageAllocator详细设计.md#31-kv-cache-与-spill)、[本机与远端回读](StorageAllocator详细设计.md#本机与远端回读) |
| [TransferEngine 概要设计](../transfer_engine/概要设计.md) | [段和传输请求](../transfer_engine/概要设计.md#43-核心概念与资源抽象)、[SDK 与 Worker 的 Set 和 Get](../transfer_engine/概要设计.md#48-datasystem-集成设计) |

实现选择和联调问题见[Allocator 与 TE 评审清单](../待讨论问题.md#一allocator-与-te-的三个评审问题)。
