---
title: HPX
description: HPX 的分布式异步模型：future/async/dataflow、locality 与组件、executor，以及为什么“分布式”三个字本身不构成选型理由。
---

# HPX

<span class="chapter-meta">04 / RUNTIMES · 约 13 分钟</span>

HPX（High Performance ParalleX）是这一章里野心最大的运行时。它想做的事情是：**让你用同一套 `async`/`future`/`dataflow` 代码，在单机多核、单机多卡、跨机集群上运行**，并且把“任务”做到百万级的轻量线程，而不是操作系统线程。

结论：**HPX 的模型值得学，但工程代价很高。** 它是为 HPC 场景设计的，构建依赖重、工具链窄、生态小；在 Windows clang64 上基本不是一条可行路径。除非你确实有跨节点任务，并且团队有能力承担运维和调试成本，否则单机的 TBB 或 Taskflow 是更划算的选择。

## 1. 它提供的四样东西

HPX 不是“把 `std::thread` 分布到多台机器”那么简单，它重新设计了执行的几个基本概念。

**轻量线程（lightweight thread）。** HPX 的线程是用户态调度的，创建成本远低于操作系统线程，栈从预分配的池里取、尺寸可配置。这让“每个小任务一个线程”成为可行写法，而不是像 `std::thread` 那样必须池化。

**带继续（continuation）的 future。** `hpx::future<T>` 支持 `.then(...)`，任务完成后直接在当前执行上下文里串下一个动作，不需要一个线程阻塞在 `get()` 上等。这是它与 `std::future` 最本质的差别——`std::future` 没有 continuation，想串联只能阻塞。

**全局地址空间（AGAS）。** `hpx::id_type` 是一个全局标识，可以在节点之间传递，指向任意 locality 上的对象。这是“分布式”部分的入口：拿到 id 就能发起远程调用，调用方不需要知道对象在哪台机器上。

**locality 与组件（component）。** 一个 locality 大致对应一个进程（一组 worker 线程 + 一块地址空间）。组件是“可以被远程创建和调用的对象”，由 server 端实现和 client 端代理组成，类似一个轻量的分布式对象模型。

```mermaid
flowchart TB
    subgraph L0["locality 0"]
        F0["future / async"]
        W0["worker 线程池<br/>轻量线程调度"]
        C0["component server"]
    end
    subgraph L1["locality 1"]
        F1["future / async"]
        W1["worker 线程池"]
        C1["component server"]
    end
    F0 -- "action（AGAS 解析 id）" --> C1
    F1 -- "action" --> C0
    C1 -- "future 回传" --> F0
```

## 2. 单机示例：async、dataflow 与并行循环

下面这段代码展示三个核心设施：`hpx::async` 发起异步任务，`hpx::dataflow` 在多个 future 就绪后自动触发，`hpx::for_loop` 做数据并行。它是**概念示例，在 Linux 上使用 HPX 3.x 语法编写，未在本仓库的 Windows clang64 环境验证**。

```cpp
#include <hpx/algorithm.hpp>
#include <hpx/execution.hpp>
#include <hpx/future.hpp>
#include <hpx/hpx_main.hpp>
#include <hpx/iostream.hpp>

#include <cstddef>
#include <vector>

int main() {
  std::vector<double> data(1'000'000, 1.0);

  hpx::future<double> sum = hpx::async([&data] {
    double s = 0.0;
    for (double v : data) s += v;
    return s;
  });

  hpx::future<double> sum_sq = hpx::async([&data] {
    double s = 0.0;
    for (double v : data) s += v * v;
    return s;
  });

  // dataflow：两个 future 都就绪后自动调用，调用线程不阻塞等待。
  hpx::future<double> ratio =
      hpx::dataflow([](double a, double b) { return a / b; }, sum, sum_sq);

  // 数据并行：与 std::execution 的 par 策略同一套用法。
  hpx::for_loop(hpx::execution::par, std::size_t{0}, data.size(),
                [&data](std::size_t i) { data[i] *= 2.0; });

  hpx::cout << "ratio = " << ratio.get() << hpx::endl;
  return 0;
}
```

编译（Linux，HPX 安装后提供包装器与 CMake 包）：

```bash
# 方式一：包装器，自动带好 include 与链接参数（部分版本不提供这个脚本，装完先 which hpxcxx）
hpxcxx -std=c++23 hello_hpx.cpp -o hello_hpx

# 方式二：CMake
# find_package(HPX REQUIRED)
# target_link_libraries(app PRIVATE HPX::hpx)
```

`hpx::hpx_main.hpp` 让你直接写 `int main()`，运行时会在进入它之前完成初始化、在线程池上调度。真正启动时的参数通过命令行传给程序，例如 `--hpx:threads=8` 控制 worker 数。这些命令与头文件路径**以你所用版本的安装文档为准**，不同发行版的包布局差异很大。

## 3. 与标准库的概念对照

| 概念 | 标准库 | HPX | 差异要点 |
| --- | --- | --- | --- |
| 异步启动 | `std::async` | `hpx::async` | 前者返回 `std::future`，后者可指定 executor 与放置位置 |
| 串联 | 无（只能 `get()` 阻塞） | `.then()` / `hpx::dataflow` | 前者靠线程等待，后者靠回调续接 |
| 并行算法 | `std::execution::par` | `hpx::execution::par` | 接口形态一致，HPX 实现更早、可分布 |
| 批量等待 | `std::when_all`（C++26） | `hpx::when_all` / `hpx::wait_all` | HPX 支持 future 容器 |
| 线程 | `std::thread` | `hpx::thread`（轻量） | HPX 线程由运行时调度，可挂起/恢复 |
| 执行单元的位置 | 进程内 | locality（进程）+ AGAS | 远程对象通过 `hpx::id_type` 寻址 |

这张表说明了一件事：**如果你只用单机部分，HPX 的 API 和 `std::execution` 高度相似，收益主要来自“更早可用 + 轻量线程 + 更好的可组合性”**；分布式能力是额外的、需要显式使用的层，不会自动生效。

## 4. 分布式部分到底要写什么

要让代码真的跨机，需要三样东西，缺一不可：

1. **组件（component）**：把要被远程调用的状态封装成 `component_base` 的派生类，用 `HPX_DEFINE_COMPONENT_ACTION` 暴露方法，再用 `HPX_REGISTER_COMPONENT` 注册。client 端拿到的是一个代理对象。
2. **locality 发现**：`hpx::find_all_localities()` 拿到所有节点的 id，`hpx::find_here()` 拿当前节点。放置策略由你在 `hpx::new_<server_type>(locality, ...)` 时决定。
3. **启动拓扑**：多进程启动，指定 AGAS 地址与节点数。单进程跑不起来“分布式”，这是部署问题，不是代码问题。

这也是 HPX 成本的主要来源：**它把“哪台机器、哪个核、哪块内存”变成了程序的一部分**。写对了很强大，写错了就是一堆跨机 RPC 把延迟放大十倍。

::: warning HPX 不是容错系统
节点崩溃时，HPX 不会自动重建任务或迁移组件——它提供的是分布式的**执行模型**，不是分布式**存储与容错**。需要容错的项目通常要在上层自己做检查点与重试，或者选择别的系统。把 HPX 当成“自带高可用的分布式框架”是常见的误解。
:::

## 5. 成熟度与适用边界

| 维度 | 现状 | 对选型的影响 |
| --- | --- | --- |
| 成熟度 | 持续开发，学术与 HPC 项目使用较多 | 生产案例集中在科研与超算，互联网后端少见 |
| 构建 | 依赖 Boost、hwloc 等，编译时间长 | CI 成本高，容器镜像大 |
| 平台 | Linux 为主；Windows 有 MSVC 支持 | clang64/MinGW 不在常规支持路径上，本页不给“已验证”的 Windows 命令 |
| API 稳定性 | 版本之间有过命名与命名空间调整 | 锁定版本，升级前读 changelog |
| 生态 | 小，文档以示例和论文为主 | 遇到问题主要靠自己读源码 |
| 工具 | 内建 performance counters、APEX 等集成 | 可观测性好于大多数自研调度器 |

判断清单：

- **值得考虑**：已经有跨节点任务；节点间通信是粗粒度的（任务级，而不是每次访存）；团队有 HPC 或 MPI 经验；能接受较长的构建与调试周期。
- **不值得**：单机多核问题（用 TBB/Taskflow）；延迟敏感的在线服务（网络 RPC 的尾延迟不可控）；Windows 桌面/服务端交付；团队里没人愿意维护这套运行时。

“不要为了‘分布式’三个字硬上”的具体含义是：**分布式的第一成本不是写代码，而是数据搬运**。把一个单机 8 核能跑完的任务拆到 4 台机器上，你会得到 4 倍的部署复杂度、网络带宽瓶颈、以及一个必须处理的“某台机器慢”问题。只有当单机确实装不下（内存、核数、数据量）时，分布式才是收益为正的选择。

## 6. 测量：轻量线程和 locality 是否真的有用

HPX 内建 performance counters，可以在启动时打印，也可以在运行时通过 API 读取。常用的观测项：

| 观测项 | 怎么看 | 期望 |
| --- | --- | --- |
| worker 线程数 | 启动参数 `--hpx:threads=N`，或运行时计数器 | 与物理核数一致，超线程是否启用要有意选择 |
| 轻量线程峰值 | 计数器里的 thread count | 远大于 worker 数才说明“轻量”在起作用 |
| 任务排队时间 | 计数器中的 queue 长度/等待时间 | 长期排队说明 worker 不够或任务阻塞 |
| 跨 locality 调用数 | 计数器/日志 | 数量级应与“任务”同阶，而不是与“数据元素”同阶 |

命令行示例（计数器名字以你的版本为准）：

```bash
./hello_hpx --hpx:threads=8 --hpx:print-counter=/threads/count/cumulative
```

输出形状是“计数器路径 + 数值”，具体数值取决于程序。真正要看的是**比值**：轻量线程峰值 / worker 数、排队时间 / 总时间。如果轻量线程峰值只有 worker 数的量级，说明你并没有用到它的核心优势，那用 TBB 会更省心。

做 A/B 的最简方法：同一个程序跑 `--hpx:threads=1` 与 `--hpx:threads=N`，比较总耗时和排队计数。加速比明显低于核数时，先怀疑任务粒度太细（调度开销）或跨节点通信太多（网络延迟），而不是怀疑 HPX 本身。

## 小结

- HPX 的价值在于**统一单机与跨机的异步执行模型**：轻量线程、带 continuation 的 future、AGAS 全局地址、locality 与组件。
- 单机用法与 `std::execution` 高度相似，收益主要是更早可用、可组合、可分布；不会自动带来性能。
- 分布式需要显式写组件、选 locality、部署多进程，成本远高于改几行 API。
- 它不提供容错；节点故障需要上层处理。
- 平台与生态限制明确：Linux 为主，Windows clang64 不是可行路径；单机问题优先 TBB/Taskflow。
