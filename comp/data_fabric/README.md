# DataFabric 设计

编码入口见[接口源码与验证方法](api/README.md)。从 [transfer_engine.h](api/include/datasystem/transfer_engine.h) 和 [yr.datasystem.v2](api/python/yr/datasystem/v2/__init__.pyi) 查看用户接口，再按模块核对内部声明。

[总体设计](概要设计.md)说明 DataSystem、传输引擎和分配器的职责边界。按评审主题阅读 [TransferEngine 概要设计](transfer_engine/概要设计.md)或 [Allocator 概要设计](allocator/概要设计.md)。

评审组件边界时，先看[源码与依赖](概要设计.md#组件目录与依赖方向)和[发布范围](概要设计.md#83-发布和兼容策略)，再看[插件发现与加载](plugin/详细设计.md)和[实例初始化](transfer_engine/详细设计.md#52-部署与初始化参数)。[评审清单](待讨论问题.md)按组件、调用链、内部模块、第三方依赖、构建与交付组织。

各篇详细设计共用[八章模板](详细设计模板.md)。第 3 章说明调用方看到的行为，第 4 章解释内部协作，第 5 章集中列出接口，第 8 章按场景验证结果。TransferEngine 总篇另设[第 9 章开源软件依赖](transfer_engine/详细设计.md#9-开源软件依赖)，说明独立包需要哪些库及其交付方式。

## TransferEngine

1. **第 1～3 章，为什么需要 TE。** 先看[现状和问题](transfer_engine/概要设计.md#1-背景与现状)、[设计目标](transfer_engine/概要设计.md#21-设计目标与问题映射)和[职责边界](transfer_engine/概要设计.md#22-设计原则与职责边界)，再对照 [DataSystem 集成和独立使用场景](transfer_engine/概要设计.md#3-典型使用场景)。
2. **第 4 章，如何完成一次传输。** 从[系统分层](transfer_engine/概要设计.md#41-transferengine-在系统中的位置)、[P2P 运行架构](transfer_engine/概要设计.md#42-transferengine-运行架构)和[核心概念与职责](transfer_engine/概要设计.md#43-核心概念与资源抽象)开始。依次阅读[业务接口](transfer_engine/概要设计.md#44-transferengine-对外接口)、[后端接入](transfer_engine/概要设计.md#45-transport-扩展机制)、[探测与按需建链](transfer_engine/概要设计.md#46-模块交互与传输流程)、[选路与分步执行](transfer_engine/概要设计.md#47-关键设计机制)，最后看 [Set 和 Get](transfer_engine/概要设计.md#48-datasystem-集成设计)。
3. **第 5～6 章，如何接入与验收。** 查阅 [C++ 用户侧接口](transfer_engine/概要设计.md#51-c-用户侧接口)，核对[接口兼容性与接入变化](transfer_engine/概要设计.md#52-接口兼容性与接入变化)和[超时语义](transfer_engine/概要设计.md#53-超时与结果判定)，再按[验收标准](transfer_engine/概要设计.md#6-设计目标达成分析与验收标准)逐项检查设计目标。

[详细设计](transfer_engine/详细设计.md)从[现有架构](transfer_engine/详细设计.md#11-现有传输架构as-is)与[目标架构](transfer_engine/详细设计.md#12-目标传输架构to-be)的差异出发，给出[验收条件](transfer_engine/详细设计.md#13-设计目标与验收条件)和[典型用例](transfer_engine/详细设计.md#3-典型使用场景usecase)。模块协作与验证方法见[类图](transfer_engine/详细设计.md#41-类图)、[关键交互](transfer_engine/详细设计.md#43-关键交互)和[测试方案](transfer_engine/详细设计.md#8-测试方案)。

**分模块阅读**　[模块职责与接口](transfer_engine/详细设计.md#模块职责与接口) → [SegmentManager](transfer_engine/SegmentManager详细设计.md) · [ControlPlane](transfer_engine/ControlPlane详细设计.md) · [Platform](transfer_engine/Platform详细设计.md) · [TransferExecutor](transfer_engine/TransferExecutor详细设计.md) · [Transport](transfer_engine/Transport详细设计.md)。

**按协议阅读**　[HIXL](transfer_engine/HIXL详细设计.md) · [SHM](transfer_engine/SHM详细设计.md) · [TCP](transfer_engine/TCP详细设计.md) · [UB](transfer_engine/UB详细设计.md)。每篇第 2.2 节标出模块位置，第 4 章说明内部协作，第 6 章集中说明性能和故障处理。

| 任务 | 推荐章节 |
| --- | --- |
| 调用 TE | [C++ 声明](transfer_engine/详细设计.md#transferengine-公开声明) · [Python 绑定](transfer_engine/详细设计.md#python-绑定) · [完成与故障处理](transfer_engine/TransferExecutor详细设计.md#完成与故障处理) |
| 访问另一个 TE 的资源 | [Segment 的发布与访问](transfer_engine/SegmentManager详细设计.md#segment-的发布与访问) · [控制通道与描述交换](transfer_engine/ControlPlane详细设计.md#控制通道与描述交换) · [段引用的关闭与刷新](transfer_engine/SegmentManager详细设计.md#段引用的关闭与刷新) |
| 构建与交付 | [安装目录和头文件](transfer_engine/详细设计.md#公开头文件与安装布局) · [开源软件依赖](transfer_engine/详细设计.md#9-开源软件依赖) · [CMake 与 Bazel](transfer_engine/详细设计.md#94-cmake-与-bazel-构建约定) · [插件构建顺序](plugin/详细设计.md#uc1-从导出声明到内置索引) · [日志接入](transfer_engine/详细设计.md#追踪与日志) |
| 集成 SDK 和 Worker | [分配器协作](transfer_engine/概要设计.md#与内存和-ssd-分配器协作) · [内存登记与段访问](transfer_engine/SegmentManager详细设计.md#内存登记与段访问) · [Set 和 Get 接入示例](transfer_engine/详细设计.md#sdk-与-worker-接入示例) |
| 适配新通道 | [Transport 契约](transfer_engine/Transport详细设计.md#54-transport-接口契约) · [HIXL](transfer_engine/HIXL详细设计.md) · [SHM](transfer_engine/SHM详细设计.md) · [TCP](transfer_engine/TCP详细设计.md) · [UB](transfer_engine/UB详细设计.md) · [存储预留接口](transfer_engine/Transport详细设计.md#ssd-与块设备) |

## Allocator

1. [Allocator 概要设计](allocator/概要设计.md)介绍内存与存储的[职责边界](allocator/概要设计.md#22-设计原则与职责边界)。先看 [C++ 用户侧接口](allocator/概要设计.md#51-c-用户侧接口)，再从[创建参数和 Worker 调用示例](allocator/概要设计.md#52-接入变化)开始，跟随一次 [Set 写入](allocator/概要设计.md#set-写入内存或存储)，核对[空间归还和异常处理](allocator/概要设计.md#44-归还注销与异常处理)。
2. [BufferAllocator 详细设计](allocator/BufferAllocator详细设计.md)说明[原生资源获取与空间管理](allocator/BufferAllocator详细设计.md#原生资源获取与空间管理)和 [FabricMem 多设备分配](allocator/BufferAllocator详细设计.md#fabricmem-多设备分配)。
3. [StorageAllocator 详细设计](allocator/StorageAllocator详细设计.md)说明[多盘和命名空间的容量约定](allocator/StorageAllocator详细设计.md#创建实例与登记)和[从分配位置到传输位置的换算](allocator/StorageAllocator详细设计.md#从分配位置到传输位置)。

## Plugin 共用插件加载框架

[Plugin 详细设计](plugin/详细设计.md)说明 Transport、Platform 与分配器如何共用动态加载能力。接入新实现时，先看[导出声明](plugin/详细设计.md#开发者扩展接口)和[内置索引](plugin/详细设计.md#uc1-从导出声明到内置索引)。排查启动问题时，按[选择与启动](transfer_engine/详细设计.md#传输后端的选择与启动)、[校验与诊断](plugin/详细设计.md#63-风险与诊断)、[多实例与退出](plugin/详细设计.md#uc4-并发首次加载与退出)的顺序检查。

## 系统架构与其他模块

- [DataFabric 总体设计](概要设计.md)说明本地分配、传输与 DataSystem 的协作。
- [MemoryEngine](memory_engine/README.md)简述后续跨节点分配与直接访问的边界。
- [待讨论问题](待讨论问题.md)列出需要进一步评审的议题。

文档描述目标设计。首期交付范围和需要在目标硬件上验证的能力见[落地步骤](transfer_engine/详细设计.md#7-落地步骤)和[测试方案](transfer_engine/详细设计.md#8-测试方案)。
