---
title: Taskflow
description: 用静态任务图表达依赖与流水线：Taskflow 的节点、条件任务、subflow、work-stealing 执行器与可视化，以及与 TBB flow::graph 的分工。
---

# Taskflow

<span class="chapter-meta">04 / RUNTIMES · 约 13 分钟</span>

Taskflow 把一个并行程序看成**一张有向无环图**：节点是任务，边是“谁必须在谁之前完成”。图在启动前构建好，之后可以反复执行成千上万次。这个模型比线程池高一层，比工作流引擎低一层，正好落在“依赖关系明确、但不想手写同步”的场景上。

结论：**依赖图是静态的、要被反复执行的，用 Taskflow；依赖靠消息流动、节点在运行期增删的，用 TBB 的 `flow::graph`。** 前者是“任务图”，后者是“数据流图”，两者长得像，语义不同。

## 1. 三个概念：图、执行器、未来

`tf::Taskflow` 只描述结构，不持有线程。`tf::Executor` 才是线程池，负责把就绪的节点分给工作线程。`executor.run(taskflow)` 返回一个 `tf::Future<void>`，`wait()` 等整张图跑完。

```mermaid
flowchart LR
    subgraph G["tf::Taskflow（结构）"]
        A["load"] --> B{"valid?"}
        B -- "0" --> C["fast_path"]
        B -- "1" --> D["slow_path"]
        C --> E["report"]
        D --> E
    end
    subgraph X["tf::Executor（执行）"]
        W0["worker 0"]
        W1["worker 1"]
        W2["worker 2"]
    end
    G -- "run()" --> X
```

执行器内部仍然是 work-stealing：每个 worker 有自己的队列，节点就绪后进入某个 worker 的队列，空闲的 worker 去偷。与 TBB 不同的是，Taskflow 的节点在**图构建时**就固定了，执行时只是按拓扑约束调度，所以单次执行的调度开销更低，图越大越明显。

这也决定了它的典型用法：**一次构图，多次执行**（片段，`executor` 与 `flow` 已创建）：

```cpp
tf::Executor executor;
tf::Taskflow flow;
// ... 构图 ...
for (int round = 0; round < 100; ++round) executor.run(flow).wait();
```

如果你的图每轮形状都不一样，Taskflow 也能做——用 subflow 在任务内部动态扩展——但那种场景通常更适合 TBB 的流图或直接写任务队列。

## 2. 最小示例：条件任务与汇合

::: warning 可选依赖
下面的代码需要 Taskflow（3.x 为 header-only），未随本仓库构建。安装方式见第 4 节。示例是一个自包含的 `main.cpp`。
:::

```cpp
#include <taskflow/taskflow.hpp>

#include <cstddef>
#include <cstdio>
#include <iostream>
#include <vector>

int main() {
  tf::Executor executor(4);
  tf::Taskflow flow;

  std::vector<double> data(1'000'000, 1.0);
  double result = 0.0;

  auto load = flow.emplace([&data] {
    for (std::size_t i = 0; i < data.size(); ++i)
      data[i] = static_cast<double>(i % 97);
  });

  // 条件任务：返回值必须是 0 或 1，分别对应第 1、第 2 个后继。
  auto decide = flow.emplace([&data] { return data.size() > 500'000 ? 1 : 0; });

  auto fast = flow.emplace([&data, &result] {
    double s = 0.0;
    for (double v : data) s += v;
    result = s;
  });

  auto slow = flow.emplace([&data, &result] {
    double s = 0.0;
    for (double v : data) s += v * v;
    result = s;
  });

  auto report = flow.emplace([&result] { std::printf("result = %.1f\n", result); });

  load.precede(decide);
  decide.precede(fast, slow);  // 0 -> fast, 1 -> slow
  fast.precede(report);
  slow.precede(report);

  flow.dump(std::cout);         // 导出 DOT，可交给 Graphviz 渲染
  std::cout << "workers = " << executor.num_workers() << '\n';

  executor.run(flow).wait();
  return 0;
}
```

三个细节值得单独说。

**条件任务的返回值决定走哪条边。** 它必须恰好有两个后继，返回 `0` 走第一个，返回 `1` 走第二个；没有走到的分支在本轮不会执行，而汇合节点 `report` 只等实际执行的那一条。这比“两条分支都跑、用 if 在里面判断”省掉了整棵子树的执行。

**`precede` 的参数顺序就是条件分支的顺序。** 写成 `decide.precede(slow, fast)` 会得到相反的行为，而且编译器不会提醒你。

**`dump` 输出的 DOT 可以直接看结构。** 图一旦复杂到十几个节点，靠读代码重建拓扑很容易出错；把 DOT 贴进 Graphviz 或任何支持 DOT 的查看器，比在脑子里跑一遍可靠。

## 3. 执行器与工作线程

| 用法 | 语义 | 注意 |
| --- | --- | --- |
| `tf::Executor ex;` | 线程数默认等于 `std::thread::hardware_concurrency()` | 在大小核机器上会开到 20 个，未必最优 |
| `tf::Executor ex(8);` | 固定 8 个 worker | 最常见的显式配置 |
| `ex.run(flow)` | 提交一次执行，返回 `tf::Future<void>` | 执行器本身是线程安全的；但图对象不是——同一张图不要被多个线程同时运行，需要并发就各建一份 |
| `ex.run_n(flow, k)` | 连续执行 k 次 | 每次仍然从根节点重新开始 |
| `ex.wait_for_all()` | 等执行器上所有任务结束 | 进程退出前调用，避免析构顺序问题 |
| `ex.num_workers()` | 读取 worker 数 | 与 `hardware_concurrency` 对照，确认没开到不该开的核上 |

任务内部可以用 `std::this_thread::get_id()` 记录自己跑在哪个线程，再把“线程 ID → 任务数”做成直方图。这是判断负载均衡最直接的手段：如果某个 worker 长期只拿到 1 个任务而其他 worker 拿到几十个，说明图的宽度不够，或者任务粒度差太多。

不要在任务里做阻塞等待（`sleep`、同步 IO、等另一个任务的结果）。worker 数是固定的，阻塞一个就少一个执行单元；Taskflow 没有“阻塞时自动补线程”的机制。

## 4. 集成：header-only

Taskflow 3.x 是纯头文件库，集成只需要一个 include 路径：

```bash
git clone --depth 1 --branch v3.7.0 https://github.com/taskflow/taskflow.git third_party/taskflow
clang++ -std=c++23 -O2 -I third_party/taskflow main.cpp -o flow_demo
```

用 CMake 管理时，`FetchContent` 比手工拷贝更省事（`GIT_TAG` 换成你锁定的版本）：

```cmake
cmake_minimum_required(VERSION 3.20)
project(flow_demo LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(taskflow
  GIT_REPOSITORY https://github.com/taskflow/taskflow.git
  GIT_TAG        v3.7.0)
FetchContent_MakeAvailable(taskflow)

add_executable(flow_demo main.cpp)
target_include_directories(flow_demo PRIVATE ${taskflow_SOURCE_DIR})
```

因为只有头文件，没有 ABI 问题：clang64、MSVC、Linux 都可以直接用同一份源码。这一点在混合工具链的团队里很实用——它不会把你拖进“这个库是 MSVC 编的”那类麻烦。

::: tip 版本差异
本页以 3.x 的接口为准。升级大版本前先确认是否仍然 header-only、`Executor` 的构造与 `dump` 是否改名；Taskflow 的 API 在小版本之间稳定，但大版本有过调整。
:::

## 5. 与 TBB flow::graph 的差异

两者都能画出一张带分支的图，但出发点是不同的。

| 维度 | Taskflow | TBB `flow::graph` |
| --- | --- | --- |
| 抽象 | 任务图：节点是“要做的事” | 数据流图：节点是“带端口的处理器” |
| 数据怎么走 | 任务间通过捕获的引用/共享内存 | 消息沿边传递，节点有输入/输出端口 |
| 图的生命周期 | 构建一次，执行多次 | 通常长期存在，消息持续流入 |
| 运行期改图 | 只能在 subflow 内扩展子图 | 可以动态增删节点、连边 |
| 条件分支 | 条件任务 + 两个后继 | 用 `multifunction_node` 或缓冲节点自行实现 |
| 单次执行开销 | 低，图已定型 | 略高，节点有队列与端口管理 |
| 可视化 | `dump()` 导出 DOT | 无内建 |
| 依赖 | 纯头文件 | 需要链接 `TBB::tbb` |

选择标准可以压缩成一句话：**如果“数据”是主角，消息在节点之间流动、速率不固定，选流图；如果“步骤”是主角，步骤之间的先后关系固定，选 Taskflow。** 一个 DAG 流水线（解析 → 转换 → 校验 → 写盘）通常属于后者；一个持续接收请求、每个节点有不同并发度的服务属于前者。

Taskflow 也支持在任务内部用 `tf::Subflow` 动态生成子图（片段，省略图对象）：

```cpp
auto parent = flow.emplace([](tf::Subflow& sf) {
  for (int i = 0; i < 4; ++i) sf.emplace([i] { /* 子任务 */ });
});
```

`Subflow` 里的节点在本轮执行时才创建，父节点会等所有子节点结束。这提供了有限的动态性，但仍然不是“消息驱动”——子图只在某一次执行里存在。

## 6. 陷阱与边界

**条件任务必须恰好两个后继。** 少一个、多一个都是错误的图，`run` 时可能抛异常或行为未定义。写完 `decide.precede(a, b)` 后，检查 `decide.num_successors() == 2`。

**捕获引用要考虑生命周期。** `flow.emplace([&] { ... })` 捕获的是栈上变量的引用，图在函数返回后仍然存在就会悬空。图的寿命超过当前作用域时，改用值捕获或 `std::shared_ptr` 持有状态。

**图可以被重复执行，但任务里的状态不会自动重置。** 如果任务往 `std::vector` 里 `push_back`，第二轮会看到第一轮的数据。要么在根任务里清空，要么让每个任务只写自己独占的槽位。

**异常会终止本轮执行。** 任务抛出异常时，执行器停止调度后续节点，异常通过 `tf::Future::get()` 重新抛出。需要部分失败继续跑的场景，自己在任务内捕获并写进结果结构。

**多个 Executor 会各自开线程。** 一个 4 worker 的 executor 加上一个 20 worker 的，不会共享线程，机器上会同时存在 24 个忙碌线程。库代码里创建 executor 尤其要小心。

**任务太短会亏。** 每个节点的调度成本在百纳秒量级；把一百万元素的循环拆成一百万个节点，时间几乎全花在调度上。节点粒度应该对齐“几十微秒以上”的工作量。

## 7. 测量：图跑得均不均

一个够用的测量程序结构如下（伪代码，变量名对应上面的示例）：

```text
1. 每个任务进入时记录 steady_clock 时间戳，退出时记录结束时间
2. 任务体写入 record[task_id] = {start, end, worker_id}
3. 主线程汇总：
   - 关键路径 = 从起点到终点最长的依赖链耗时之和
   - 实际总时长 = 最后一个 end - 第一个 start
   - 关键路径占比 = 关键路径 / 实际总时长（越接近 1 越说明图已经跑满）
```

判读方法：

| 现象 | 含义 | 处理 |
| --- | --- | --- |
| 实际总时长 ≈ 关键路径 | 已经跑满，图的结构就是上限 | 优化最长的那个任务，或把它的内部再并行化 |
| 实际总时长远大于关键路径 | 有 worker 空闲或任务排队 | 增加图的宽度、调整任务粒度 |
| 某个 worker 的任务数远高于其他 | 任务分配不均 | 检查是否有一条长链被固定在一个 worker 上 |
| 节点数不多但耗时波动大 | 任务体里有阻塞或缓存未命中 | 用 Tracy/perf 看具体位置 |

`flow.dump()` 的 DOT 输出配合上面的时间戳，能直接看出“哪条边在等”。这比看 CPU 利用率有用得多——利用率只告诉你“忙不忙”，不告诉你“在等谁”。

## 小结

- Taskflow 是静态任务图 + work-stealing 执行器：图构建一次，可反复执行，单次调度开销低。
- 条件任务返回 0/1 选择后继，必须恰好两个；`precede` 的参数顺序决定分支方向。
- `tf::Subflow` 提供有限的运行期扩展能力，但整体仍是任务图而不是数据流图。
- 与 TBB 流图的分界：数据在流 → 流图；步骤有先后 → Taskflow。
- 纯头文件集成，没有 ABI 负担；注意任务粒度、引用捕获的生命周期、executor 数量。
