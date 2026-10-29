---
title: 课程地图
description: 十章内容、四条学习路线，以及本教程的约定与代码环境。
---

# 课程地图

<span class="chapter-meta">GUIDE / 开始 · 约 8 分钟读完</span>

这是一套写给**已经会写 C++、但还没真正掌控线程**的工程师的课程。它不满足于解释 API 签名，而是沿着一条完整的因果链往下走：

> 你的代码开了几个线程 → 线程被调度到哪颗核 → 核访问的是哪一级缓存 → 数据落在哪个 NUMA 节点 → 一次跨节点访存要多花多少纳秒。

大部分并发问题，最后都能落在这条链的某一环上。只看 `std::mutex` 的文档，永远解释不了“为什么加了锁还是慢”“为什么 32 核跑不过 8 核”。

## 你会学到什么

- **语义层**：C++ 内存模型、happens-before、六种 `memory_order`，以及如何用它们证明代码正确。
- **工具层**：标准库并发设施、oneTBB/OpenMP/Taskflow/HPX/Seastar、无锁队列与分配器。
- **硬件层**：缓存行、伪共享、TLB、大页、NUMA 节点距离、内存带宽、中断亲和。
- **系统层**：Linux 与 Windows 的绑核 API、cpuset/isolcpus、实时调度、`perf`/VTune/Tracy。
- **工程层**：线程池、work-stealing、NUMA 感知流水线、基准测试与上线检查清单。

## 四条学习路线

<div class="path-grid">
  <div class="path-card">
    <h3>路线 A · 系统补齐（推荐）</h3>
    <p>第一次系统学习并发，或长期只写业务代码。按因果链顺序读，配套示例逐个编译。</p>
    <span class="route">01 → 02 → 03 → 06 → 07 → 08 → 09</span>
  </div>
  <div class="path-card">
    <h3>路线 B · 面试与八股</h3>
    <p>时间有限，先建立正确心智模型，再补高频考点：内存序、死锁、线程池、伪共享。</p>
    <span class="route">01 → 03 → 02/thread → 02/mutex → 09/thread-pool → 10/checklist</span>
  </div>
  <div class="path-card">
    <h3>路线 C · 线上排障</h3>
    <p>服务已经慢了，需要定位是锁、缓存、NUMA 还是 IO。直接从测量方法切入，再回补原理。</p>
    <span class="route">08/toolbox → 06/measurement → 03/false-sharing → 07/isolation → 09/benchmarking</span>
  </div>
  <div class="path-card">
    <h3>路线 D · 基础设施 / 低延迟</h3>
    <p>做交易、网关、存储、数据库内核。关注 thread-per-core、绑核、分配器与尾延迟。</p>
    <span class="route">03 → 05 → 04/seastar → 06 → 07 → 08 → 09/low-latency</span>
  </div>
</div>

## 章节速览

| 章 | 主题 | 核心问题 |
| --- | --- | --- |
| [01](/01-foundations/) | 并发基础与成本 | 开线程到底贵在哪？什么时候该用异步而不是并发？ |
| [02](/02-std-thread/) | 标准库并发设施 | `mutex`、`atomic`、`future`、`latch` 各自解决什么问题？ |
| [03](/03-memory-model/) | 内存模型与无锁 | `relaxed` 放松了什么？无锁结构凭什么正确？ |
| [04](/04-runtimes/) | 并发运行时 | TBB/OpenMP/Taskflow/HPX/Seastar 的模型差异与选型 |
| [05](/05-infra-libs/) | 高性能基础设施库 | 队列、分配器、SIMD、事件循环、性能分析怎么选 |
| [06](/06-numa/) | NUMA | 内存为什么会在“别人的节点”上？first-touch 怎么用？ |
| [07](/07-affinity/) | 绑核与调度 | 线程该钉在哪？隔离核、cgroup、实时优先级怎么配？ |
| [08](/08-systems/) | 系统与硬件 | 缓存、TLB、带宽、IO、中断，瓶颈到底在哪一层？ |
| [09](/09-practice/) | 动手实战 | 从零写线程池、work-stealing、NUMA 流水线 |
| [10](/10-reference/) | 速查与延伸 | 上线前查什么？术语怎么对照？下一步读什么？ |

## 本教程的约定

**代码环境。** 默认使用 Windows 上的 **clang 22（MSYS2 clang64，libc++）** 与 `-std=c++23`，构建系统为 CMake + Ninja。Linux 专有 API（`numactl`、`sched_setaffinity`、`cpuset`）会明确标注，并在 WSL2 或原生 Linux 上验证。所有可运行示例都在仓库的 `examples/` 下，配套脚本见[环境与工具链](/guide/setup)。

**代码风格。** 示例优先完整可编译，省略 `#include` 时会用注释说明。涉及未定义行为的地方会显式标出，不用“一般能跑”糊弄过去。性能数字标注测量环境；没有测过的数字，会写成量级而不是精确值。

**阅读标记。**

::: tip 实践建议
带这个标记的段落是可以直接照做的操作，通常包含命令或配置。
:::

::: warning 常见陷阱
带这个标记的段落是真实项目里反复出现的问题，值得停下来想一想。
:::

::: danger 未定义行为
带这个标记的段落涉及 C++ 标准未定义行为，或者依赖特定实现的假设。生产代码不要照抄。
:::

**关于数字。** 不同 CPU、不同内核版本、不同编译器优化级别下，延迟和吞吐会差一个数量级。本教程给出的数字用于建立**数量级直觉**，不是 benchmark 结论。真正的结论永远来自你在目标机器上的测量。

## 先修知识

- 能读懂现代 C++（C++17 起：`auto`、lambda、移动语义、RAII）。
- 知道进程和虚拟内存的基本概念。
- 会用命令行编译一个 `.cpp` 文件。
- 不需要事先懂 NUMA 或体系结构，第 06–08 章会从零讲。

准备好了就从[环境与工具链](/guide/setup)开始，或者直接进入[第 01 章](/01-foundations/)。
