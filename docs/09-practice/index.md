---
title: 动手实战：从能跑到跑得对
description: 本章的四个项目、运行方式、每个项目的验收标准，以及为什么这些示例不能直接抄进生产。
---

# 动手实战：从能跑到跑得对

<span class="chapter-meta">09 / PRACTICE · 约 8 分钟</span>

前八章讲的是「为什么」。这一章只有一个目标：把那些机制写成能编译、能跑、能被验证的代码。全书只有这一章要求**构建必须通过、测试必须通过**——因为并发代码的正确性无法靠阅读证明，只能靠跑。

本章有四个项目和一个测量框架。它们都不追求性能极限，而是追求**每一行都能解释清楚**：为什么这里要通知、为什么那里要判空、为什么窃取要从头部拿、为什么这条队列必须有界。

## 五个可运行目标

| 目标 | 源文件 | 回答的问题 | 验证方式 |
| --- | --- | --- | --- |
| 固定线程池 | `thread_pool.cpp` | 任务怎么排队、怎么停、异常怎么回来 | 256 个任务求和、异常穿透、背压、停止语义 |
| work-stealing 调度器 | `work_stealing.cpp` | 负载不均时任务怎么流动 | 递归求和对比闭式解、任务恰好执行一次 |
| NUMA 流水线 | `numa_pipeline.cpp` | 生产者与消费者怎么分工、批量有什么用 | 校验和、每节点入队出队计数、排队停留时间 |
| 低延迟握手 | `low_latency.cpp` | 忙等和阻塞到底差多少 | 三种等待方式的 p50/p99 分布 |
| 基准框架 | `benchmark.cpp` | 怎么证明你的数字不是噪声 | 时钟粒度、复测漂移、p99/p50 |

这些目标都在 `examples/09-practice/` 下，共享的工具头文件在 `examples/common/`：

```text
examples/
├── common/
│   ├── stopwatch.h     # steady_clock 计时、分位数、时钟粒度探针
│   ├── affinity.h      # available_cpus() / pin_to() / current_cpu()
│   └── numa.h          # 节点数、当前节点、节点 CPU 掩码（Linux 降级返回 -1）
└── 09-practice/
    ├── CMakeLists.txt
    ├── thread_pool.cpp
    ├── work_stealing.cpp
    ├── numa_pipeline.cpp
    ├── low_latency.cpp
    └── benchmark.cpp
```

## 怎么跑

在仓库根目录执行。脚本会把 `C:\msys64\clang64\bin` 加进 `PATH`，配置 CMake、编译，再跑 `ctest`：

```powershell
.\scripts\build-examples.ps1 -Run
```

只想跑本章的目标：

```powershell
cmake --build build --target thread_pool work_stealing numa_pipeline low_latency benchmark
ctest --test-dir build -R "thread_pool|work_stealing|numa_pipeline|low_latency|benchmark" --output-on-failure
```

想看完整输出（`ctest` 默认只在失败时打印），直接运行可执行文件：

```powershell
.\build\09-practice\thread_pool.exe
.\build\09-practice\low_latency.exe
```

每个用例的超时都设为 60 秒（在 `examples/09-practice/CMakeLists.txt` 里通过 `set_tests_properties(... TIMEOUT 60)` 设置）。本机上五个目标合计约 1.5 秒，其中 `thread_pool` 稍慢，因为它要跑 5 万个任务测吞吐。

环境要求：

- Windows + MSYS2 clang64（clang 22，libc++），或 Linux + clang/gcc 任一支持 C++23 的版本。
- CMake 3.20 以上，Ninja。
- 不需要任何第三方库：`thread_pool` 只用标准库，`numa_pipeline` 只用 Win32 / POSIX API。

## 每个项目的验收标准

「跑完没崩」不是验收标准。下面这些是本章代码自己打印并断言的，你应当能逐条看懂它在证明什么：

| 项目 | 必须看到的输出 | 它在证明什么 |
| --- | --- | --- |
| 线程池 | `256 个任务的返回值求和正确`、`任务抛出的异常通过 future 原样传回调用方` | 任务与返回值一一对应；异常没有被吞掉，也没有把工作线程带死 |
| 线程池 | `shutdown_now() 只允许正在跑的那个任务完成`、`future 抛 broken_promise` | 停止语义是明确的：丢弃的任务不会被静默遗忘 |
| work-stealing | `递归求和结果与闭式解一致`、`1000 个任务每个恰好执行一次` | 窃取不会导致重复执行或丢失 |
| NUMA 流水线 | `enqueued 100000, dequeued 100000`、`校验和正确` | 每条消息恰好被消费一次，队列没有吞数据 |
| 低延迟 | `每一轮都收到应答（没有被吞掉的唤醒）` | 握手协议没有丢失唤醒，样本数等于轮数 |
| 基准框架 | `时钟本底大于 0`、`vector-sum 的校验和与 std::accumulate 一致` | 计时链路可用；被测代码没有被优化掉 |

最后一条尤其重要：如果编译器把被测循环整个删掉，你会测到一个漂亮的 0 ns——本章 `benchmark.cpp` 和 `work_stealing.cpp` 都专门处理了这个陷阱，细节见[基准测试方法论](./benchmarking)。

## 这张图的边界：不要直接抄进生产

这些代码是**教学实现**，为可读性做了明确的取舍。上线前至少要考虑：

| 教学实现 | 生产环境的问题 | 该往哪走 |
| --- | --- | --- |
| 工作队列是一把互斥量 + `std::deque` | 高并发下这把锁就是全局串行点 | 分片队列、无锁队列（见 [/05-infra-libs/lockfree-queues](/05-infra-libs/lockfree-queues)） |
| work-stealing 的每个 deque 各自加锁 | 窃取路径每次都要抢锁 | Chase-Lev 环形缓冲、TBB 的 `task_arena` |
| 固定线程数，任务无优先级 | 长任务会阻塞短任务（队头阻塞） | 分级队列、任务窃取 + 优先级、专门的 IO 线程 |
| 停止只有「跑完」和「丢弃」两种 | 真实系统需要超时、取消传播、优雅降级 | `std::stop_token` 贯穿任务签名 |
| 没有可观测性 | 出问题时看不到队列深度、拒绝数、延迟分布 | 每线程计数器 + 周期性导出 |
| 内存分配器是默认的 | 多线程下 malloc 的 arena 争用、NUMA 落点不可控 | jemalloc/tcmalloc、NUMA 感知分配 |

::: warning 一个常见的误读
「示例能跑通」不等于「模式可以直接用」。线程池的价值在于**结构**（有界队列 + 条件变量 + 停止协议），而不是这三十行代码本身。把它接进项目时，先问清楚：谁负责背压？停止时在跑的任务怎么办？任务里抛异常谁负责记日志？
:::

## 建议的阅读顺序

1. 先读[手写线程池](./thread-pool)，它是后面所有内容的地基：work-stealing 的终止条件、NUMA 流水线的队列，都是同一套条件变量规则的变体。
2. 再读 [work-stealing](./work-stealing)，理解「任务粒度」这个在 04 章只出现一次的词，为什么决定了加速比。
3. 然后是 [NUMA 流水线](./numa-pipeline)：把线程、队列、内存落点三件事放进同一个程序。
4. [低延迟服务案例](./low-latency) 会打破前几页的乐观：同样的握手，加上一次真正的睡眠，代价差 48 倍。
5. 最后读[基准测试方法论](./benchmarking)，回头审视前面所有数字是怎么来的。

## 前置知识

- C++17 起的基本设施：`std::thread`、`std::mutex`、`std::condition_variable`、`std::future`。
- 知道什么是数据竞争（[数据竞争、死锁与排查](/03-memory-model/hazards)）。
- 能在命令行编译一个 `.cpp` 文件；不需要事先懂 CMake。

准备好了就从[手写线程池](./thread-pool)开始。读的时候建议开着编辑器对照源码，文档里的每一段代码路径都真实存在。
