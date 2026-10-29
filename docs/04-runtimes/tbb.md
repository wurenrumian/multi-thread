---
title: oneTBB
description: 用 work-stealing 线程池理解 oneTBB 的任务模型，掌握 parallel_for / parallel_reduce / task_group / flow::graph 的取舍，以及在 Windows clang64 下的安装与 CMake 集成。
---

# oneTBB

<span class="chapter-meta">04 / RUNTIMES · 约 14 分钟</span>

oneTBB（Threading Building Blocks）是这一章里最“默认”的第三方运行时：它不是编译器扩展，也不是框架，而是一个**带 work-stealing 调度器的任务库**。当你需要一个比 `std::thread` 线程池更聪明、又不想把程序改造成 Seastar 那种形态的执行引擎时，它是第一候选。

本页的结论是：**TBB 解决的是“任务粒度不可预知 + 需要负载均衡”的问题**。如果你的循环每轮工作量相同、线程数固定，OpenMP 的静态分块更简单也更快；如果你的依赖图是静态的、需要反复执行，Taskflow 的图模型更直接。TBB 的位置在两者之间：递归分治、不规则循环、嵌套并行，以及需要流图的场景。

## 1. work-stealing 的心智模型

TBB 的执行单元由调度器统一管理：默认创建与可用硬件线程数相同的工作线程（worker）。每个 worker 有一个双端队列，它产生的任务压入自己的队列尾部，也优先从尾部取出执行——这是 LIFO，等价于深度优先，好处是刚分裂出来的子任务大概率还在缓存里。

worker 空闲时会去别的 worker 队列的**头部**偷一个任务，连续偷不到就先自旋、再退避睡眠。头部是最早进入队列的，通常是粒度较大、尚未被细分的那一层，偷一次能顶很久，减少了窃取次数。

```mermaid
flowchart LR
    subgraph W0["worker 0"]
        Q0["deque<br/>尾部 push/pop<br/>（LIFO，深度优先）"]
    end
    subgraph W1["worker 1"]
        Q1["deque<br/>空闲时从别人头部偷"]
    end
    subgraph W2["worker 2"]
        Q2["deque"]
    end
    Q0 -- "steal（FIFO）" --> Q1
    Q1 -- "steal（FIFO）" --> Q2
    Q2 -- "steal（FIFO）" --> Q0
```

这个模型直接推出两条实践规则。

**第一，任务不能切得太碎。** 每次 fork 都有入队、可能的唤醒和窃取成本，量级在百纳秒到微秒之间；如果一个任务只做几十次算术，调度开销会超过计算本身。经验值是让最底层任务至少运行**几十微秒**，对应简单循环的几千到几万次迭代，具体数字必须靠扫描 `grain size` 测出来，不能照抄。

**第二，任务之间尽量不共享可写状态。** work-stealing 不保证哪个线程执行哪个任务，今天在 worker 0 上跑的分块明天可能被 worker 3 偷走。任何“第 i 个线程写第 i 个槽位”的假设都会失效——而这类假设往往就是伪共享和竞争的来源。

## 2. 五个常用入口

| 入口 | 解决的问题 | 关键语义 | 什么时候别用 |
| --- | --- | --- | --- |
| `tbb::parallel_for` | 区间上的独立迭代 | 自动把 `blocked_range` 递归二分，支持嵌套 | 迭代之间有依赖、循环体阻塞 |
| `tbb::parallel_reduce` | 区间上的归约 | 每个分块有独立累加器，再用 combine 合并 | 归约操作不满足结合律（浮点顺序敏感） |
| `tbb::task_group` | 动态 fan-out/fan-in | `run()` 提交、`wait()` 汇合，可嵌套 | 需要跨调用生命周期管理任务 |
| `tbb::flow::graph` | 数据流图 | 节点有端口，消息驱动，运行期可增删节点 | 图是静态的、每轮都要重跑 |
| `tbb::concurrent_queue` | 多生产者多消费者队列 | `push`/`try_pop`，**不阻塞** | 消费者需要阻塞等待时用 `concurrent_bounded_queue` |

`parallel_for` 与 `parallel_reduce` 是同一个调度器的两种外壳：它们把你的区间递归切成子区间，切到 `grain size` 以下就直接执行。`task_group` 则给你手动 fork 的权利——适合“我知道有 4 件不同的事，但它们的耗时差别很大”的场景。

## 3. 最小示例：归约、任务组与流图

::: warning 可选依赖
下面的代码需要 oneTBB，未随本仓库构建。安装方式见第 5 节；链接时用 CMake 的 `TBB::tbb` 目标（或对应的导入库）。第一个示例是自包含的 `main.cpp`。
:::

```cpp
#include <tbb/blocked_range.h>
#include <tbb/concurrent_queue.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>
#include <tbb/task_arena.h>
#include <tbb/task_group.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <vector>

namespace {

double element(std::size_t i) {
  const double x = static_cast<double>(i);
  return std::sqrt(x) * std::log1p(x);
}

double reduce_with_grain(std::size_t n, std::size_t grain) {
  return tbb::parallel_reduce(
      tbb::blocked_range<std::size_t>(0, n, grain), 0.0,
      [](const tbb::blocked_range<std::size_t>& r, double acc) {
        for (std::size_t i = r.begin(); i != r.end(); ++i) acc += element(i);
        return acc;
      },
      [](double a, double b) { return a + b; });
}

}  // namespace

int main() {
  constexpr std::size_t n = 20'000'000;
  std::cout << "arena concurrency = "
            << tbb::this_task_arena::max_concurrency() << '\n';

  for (const std::size_t grain : {256u, 4096u, 65536u}) {
    const auto t0 = std::chrono::steady_clock::now();
    const double sum = reduce_with_grain(n, grain);
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    std::cout << "grain=" << grain << " sum=" << sum << " us=" << us << '\n';
  }

  // task_group：四段互不相同的任务，结果写入互不重叠的下标。
  std::vector<double> parts(4, 0.0);
  tbb::task_group tg;
  for (std::size_t k = 0; k < parts.size(); ++k) {
    tg.run([&parts, k, n] {
      const std::size_t lo = n / 4 * k;
      const std::size_t hi = (k == 3) ? n : n / 4 * (k + 1);
      double acc = 0.0;
      for (std::size_t i = lo; i < hi; ++i) acc += element(i);
      parts[k] = acc;
    });
  }
  tg.wait();

  double total = 0.0;
  for (double v : parts) total += v;
  std::cout << "task_group total = " << total << '\n';
  return 0;
}
```

这段代码里有两个容易忽略的细节。`parallel_reduce` 的 lambda 有两个：第一个接收 `(子区间, 初值)` 并返回新的部分和，第二个把两个部分和合并。TBB 可能以任意顺序、任意组合调用它们，所以**归约必须满足结合律**；浮点加法不满足严格结合律，换顺序会得到最后几位不同的结果，这是可接受的，但如果你的业务要求逐位可复现，就得改用定点或 Kahan 求和。

第二个细节是 `parts[k] = acc`：四个任务写四个不同的 `double`。它们很可能落在同一批缓存行上，仍然会有伪共享，只是任务粒度够大时影响被摊薄。要彻底消除，可以把结果槽位定义成 `struct alignas(64) Slot { double value; };` 再开一个 `std::array<Slot, 4>`，让每个槽独占一条缓存行；更简单的做法是让 `task_group` 的每个任务把结果写进自己的局部变量，再通过 `std::packaged_task` 或 `std::promise` 交回来。

`flow::graph` 换的是一种形状：节点不是一次性任务，而是带端口的处理器，消息沿边流动。它适合“数据持续到达、每个节点有自己并发度”的服务，不适合一次性的 DAG——那是 Taskflow 的强项。

```cpp
#include <tbb/flow_graph.h>

#include <iostream>

int main() {
  tbb::flow::graph g;

  tbb::flow::function_node<int, int> square(
      g, tbb::flow::unlimited, [](int v) { return v * v; });

  tbb::flow::function_node<int> sink(
      g, tbb::flow::serial,
      [](int v) {
        std::cout << v << '\n';
        return tbb::flow::continue_msg{};
      });

  tbb::flow::make_edge(square, sink);

  for (int i = 0; i < 8; ++i) square.try_put(i);
  g.wait_for_all();
  return 0;
}
```

`unlimited` 与 `serial` 控制单个节点的并发度：`square` 可以同时处理多条消息，`sink` 一次只处理一条，因此输出顺序不保证。这个“每节点独立并发度”是流图相对任务图的主要优势，也是它的主要成本——每个节点都有队列和同步，节点太多时框架开销会盖过计算。

## 4. task_arena 与 NUMA 约束

默认的 TBB arena 使用整个进程可见的所有硬件线程。`tbb::task_arena` 让你划出一个**子执行域**：指定并发上限、绑定到某个 NUMA 节点、或者只使用某类核心。

```cpp
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>

#include <atomic>
#include <cstddef>
#include <iostream>

int main() {
  tbb::task_arena::constraints c;
  c.set_max_concurrency(4);
  c.set_numa_id(0);  // constraints 在 oneTBB 2021.5 前后引入，各版本可用性以官方文档为准

  tbb::task_arena arena(c);
  std::atomic<int> executed{0};

  arena.execute([&] {
    tbb::parallel_for(std::size_t{0}, std::size_t{1000}, [&] (std::size_t) {
      executed.fetch_add(1, std::memory_order_relaxed);
    });
  });

  std::cout << "arena max_concurrency = " << arena.max_concurrency()
            << ", executed = " << executed.load() << '\n';
  return 0;
}
```

`constraints` 还能表达 `max_threads_per_core`（控制是否用满 SMT）和 `core_type`（在大小核机器上只挑 P-core 或 E-core）；`core_type` 是较新版本才补上的，用前查你所用版本的官方文档。这些约束是**建议而不是硬隔离**：arena 里的线程仍然由操作系统调度，`set_numa_id` 只是让 TBB 在这个节点的处理器掩码上创建线程，并不会阻止内核把别的进程调度到同一批核上。

::: warning 单节点机器上观察不到 NUMA 效果
本机是 20 逻辑核的**单 NUMA 节点**，`set_numa_id(0)` 与不设置没有可测差异。要验证跨节点行为，需要双路机器或至少两个 NUMA node 的虚拟机，并用 `numastat`/`/proc/<pid>/numa_maps` 确认内存落点（方法见 [NUMA 感知的调度](/06-numa/scheduling)）。不要在没有多节点的环境里宣称“TBB 的 NUMA 优化有效”。
:::

需要限制**整个进程**的并行度（而不是某个 arena）时，用全局控制（片段，省略 `main`，放在需要生效的作用域里）：

```cpp
#include <tbb/global_control.h>

tbb::global_control gc(tbb::global_control::max_allowed_parallelism, 8);
```

它在生命周期内生效，适合“上层框架已经开了一批线程，我不想再开满”的场景。注意它限制的是 TBB 自己的 worker 数，不会影响 `std::thread`。

## 5. 在 Windows clang64 上安装与链接

MSYS2 的 clang64 仓库里有预编译的 oneTBB，必须使用 `mingw-w64-clang-x86_64-` 前缀的包，才能和 libc++ 的 ABI 对上：

```bash
pacman -S mingw-w64-clang-x86_64-tbb
```

安装后头文件在 `/clang64/include/tbb`（新版同时提供规范路径 `oneapi/tbb`，`tbb/` 下面是兼容用的转发头，两者都能用），库在 `/clang64/lib`。CMake 侧只需要 `find_package`，oneTBB 自带 config 文件，会导出 `TBB::tbb` 目标：

```cmake
cmake_minimum_required(VERSION 3.20)
project(tbb_demo LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(TBB REQUIRED)

add_executable(tbb_demo main.cpp)
target_link_libraries(tbb_demo PRIVATE TBB::tbb)
```

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_COMPILER=clang++
cmake --build build
./build/tbb_demo
```

::: danger 不要混用 ABI
MSVC 构建的 `tbb12.lib` 与 clang64 的 `libtbb12.dll.a` 不能互换：异常、`std::string` 布局、分配器都不是同一套。要么整个项目走 clang64 + libc++，要么整个项目走 MSVC。混链的典型症状是运行时在 TBB 内部崩溃，或者 `std::exception` 跨 DLL 传播时崩溃。
:::

## 6. 陷阱与边界

**嵌套并行会叠加而不是替换。** 在 `parallel_for` 内部再调用 `parallel_for` 是安全的（TBB 会把内层任务放进同一个 arena），但如果你在 TBB 任务里调用 OpenMP 或自己的线程池，两边都以为自己独占机器，线程数会相乘。判断方法：打印 `tbb::this_task_arena::max_concurrency()` 和 `omp_get_max_threads()`，看它们是否都等于核数。

**`concurrent_queue` 的 `try_pop` 不等待。** 消费者习惯性写成 `while (!q.try_pop(v)) {}` 就是忙等，会把一个核烧满。需要阻塞语义时换 `tbb::concurrent_bounded_queue`，它有阻塞的 `pop()` 和容量上限，天然带背压。

**`task_group` 一定要显式 `wait()`。** 不要依赖析构函数的隐式汇合，也不要在 `wait()` 之前让捕获的引用离开作用域。

**异常会传播，但只在 `wait()` 处。** 任务里抛出的异常被保存下来，在 `wait()` 时重新抛出；如果同时有多个任务抛异常，只有其中一个会被传播，其余被丢弃。需要完整错误信息时，自己在任务里捕获并写入结果结构。

**流图节点不是免费的。** `flow::graph` 的每个节点都有队列和互斥，适合“消息在节点间流动”的结构；把一个大循环硬拆成几百个 `function_node` 只会更慢。

## 7. 测量：怎么知道分块调对了

三个必看指标，都能从上面的示例里打印出来：

| 指标 | 怎么取 | 判读 |
| --- | --- | --- |
| 总耗时随 grain 的变化 | 固定 `n`，扫 `{256, 4096, 65536, 1M}` | 曲线呈 U 形：左侧是调度开销，右侧是负载不均 |
| 每个 worker 处理的任务数 | 在任务体里 `counts[this_task_arena::current_thread_index()]++` | 差异长期超过 2 倍说明任务粒度或数据分布有问题 |
| CPU 利用率 | 任务管理器 / `perf stat -e task-clock`（Linux） | 低于核数的 70% 通常是阻塞或粒度太细 |

输出形状如下。除了 `arena concurrency` 由机器决定（本机 20 逻辑核时通常报 20），其余数值必须自己测，不要照抄任何文章里的数字：

```text
arena concurrency = <硬件线程数>
grain=256 sum=<校验和> us=<微秒>
grain=4096 sum=<同上> us=<微秒>
grain=65536 sum=<同上> us=<微秒>
task_group total = <与上面之和一致>
```

读法是看相对关系，不是绝对值：如果 `grain=256` 明显慢于 `grain=4096`，说明调度开销占主导，往上调；如果 `grain=65536` 开始变慢，说明尾部只剩少数 worker 在干活，往下调。这套扫描比任何“经验值”都可靠。三次 `sum` 必须一致（在浮点结合律允许的误差内），否则说明归约写错了。

::: tip 和 OpenMP 的对比方法
同一个循环分别用 `#pragma omp parallel for schedule(static)` 和 `tbb::parallel_for` 实现，固定线程数、固定数据规模、都绑核，比较总耗时和尾部阶段。如果 OpenMP 版本已经接近线性加速，TBB 不会更快——它的优势在负载不均时才会显现。
:::

## 小结

- TBB 的核心是一个 work-stealing 线程池：自己队列尾部 LIFO 执行，空闲时偷别人头部，天然深度优先、天然负载均衡。
- `parallel_for`/`parallel_reduce` 是区间切分的外壳，`task_group` 是手动 fork-join，`flow::graph` 是消息驱动图，四者共用同一个调度器。
- 任务粒度是最重要的旋钮，必须扫描 grain 测出来；任务太小是调度开销，太大是尾部不均。
- `task_arena::constraints` 能表达并发上限、NUMA 节点、核心类型，但它是建议不是隔离，单节点机器上无法验证 NUMA 效果。
- clang64 下用 `pacman -S mingw-w64-clang-x86_64-tbb`，CMake 里链接 `TBB::tbb`，永远不要和 MSVC 构建的库混用。
