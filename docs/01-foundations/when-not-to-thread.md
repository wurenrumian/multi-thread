---
title: 什么时候不该开线程
description: 线程数、阻塞、锁竞争、内存放大与可调试性五个判断维度，一张决策清单，以及批处理、事件循环、任务库、协程四种替代方案。
---

# 什么时候不该开线程

<span class="chapter-meta">01 / FOUNDATIONS · 约 16 分钟</span>

结论：**“加个线程”在大多数场景下是一个错误的默认答案**。开线程只在三个条件同时成立时划算：存在真实的等待可以被重叠、任务粒度远大于创建与切换成本、共享状态少到不需要频繁同步。这一页给出一张五问清单、两种量化方法，以及四种替代方案——它们都能把同一件事做完，而且更便宜。

## 一、五个问题

拿到需求时按顺序问，任何一问的答案是“危险信号”，就先别写 `std::thread`。

| 维度 | 要问自己的问题 | 危险信号 | 该做什么 |
| --- | --- | --- | --- |
| 线程数 | 并发任务数会不会长期超过逻辑核数？ | 线程数 > 2× 逻辑核；p99 抖动随负载线性上升 | 固定大小线程池，大小取物理核数；排队放在队列里，不要放在线程里 |
| 阻塞 | 每个任务里有没有同步阻塞调用？ | 文件读、DNS 解析、同步 RPC、长临界区、`sleep` | 换异步 API / 事件循环 / 协程；若只能阻塞，按 $1 + T_{\text{等待}}/T_{\text{计算}}$ 放大线程数并设硬上限 |
| 锁竞争 | 关键区每秒被进入多少次？有几个写者？ | > $10^5$ 次/秒且有多个写者；临界区里有系统调用或分配 | 分片（sharding）、per-thread 累加后合并、无锁队列、读写分离 |
| 内存放大 | 每线程的栈与缓冲 × 线程数是多少？ | 1000 线程 × 1 MiB = 1 GiB 虚拟地址；每线程 256 KiB 缓冲 | 缩小栈、改用协程、批处理；把“每线程一份”改成“每批一份” |
| 可调试性 | 出问题时能不能复现、能不能定位？ | 竞态只在生产出现；断点一停就复现不了；日志本身改变时序 | 减少共享写、把逻辑做成单线程可测、加确定性记录与压力测试 |

五个维度里，最容易被忽略的是最后一条。线程数、阻塞、锁竞争都能靠压测暴露，调试成本却要等到线上事故才结算。

## 二、一张判定流程

```mermaid
flowchart TD
  A["任务里有阻塞等待吗"] -->|"没有，纯计算"| B["CPU 密集"]
  A -->|"有"| C["等待能用异步 API 表达吗"]
  B --> D["线程池 / 任务库，线程数 = 物理核数"]
  C -->|"能"| E["事件循环 / 协程，少量线程撑大量并发"]
  C -->|"不能，只有同步 API"| F["线程池 + 按 1+等待/计算 放大，设硬上限"]
  D --> G["共享状态按线程分片，避免伪共享"]
  E --> H["检查是否有慢 handler 会阻塞整个循环"]
  F --> I["检查内存与调度延迟，别超过 2× 逻辑核"]
```

这张图的三个出口对应三种完全不同的系统形态。走错出口的代价不是“慢一点”，而是“怎么调都调不动”。

## 三、线程数超过核数会发生什么

每个线程都要付出与“是否在跑”无关的固定成本：

- **栈**：Windows 默认保留 1 MiB 虚拟地址（Linux pthread 默认 8 MiB），触及的页才提交。
- **内核对象**：执行体结构 + 内核栈，几十 KiB 的非分页内存。
- **调度开销**：线程在就绪队列里排队，每次被选中都要恢复上下文、面对冷缓存。
- **内存放大**：每个线程的缓冲区、TLS、连接状态都是“线程数 × 单份大小”。

后果按严重程度排列：

1. **时间片被切碎**。20 核上跑 200 个线程，平均每个线程只有 10% 的时间在运行，其余时间在等调度；缓存和 TLB 每次回来都要重新预热。
2. **调度延迟进入 p99**。一个线程从就绪到真正上核，在 200 线程 / 20 核的配置下典型是 0.1–1 ms 量级。对 p99 只有 5 ms 目标的服务，这一项就吃掉 20%。
3. **内存被“保留”吃掉**。2000 个线程意味着 2 GiB 的栈保留；64 位进程不会立刻崩，但提交量、页表项、工作集都在涨，fork 与 core dump 都会变得很慢。
4. **缓存与带宽争用**。线程越多，同一批数据在更多核之间复制，L3 命中率下降，内存带宽先饱和。

::: warning 常见陷阱
“线程池大小 = CPU 核数 × 2”这条建议来自“IO 有一定占比”的假设。纯计算任务照抄会把线程数翻倍，然后疑惑为什么吞吐没涨、尾延迟变差。线程数的第一原则是**先分类任务，再决定倍数**。
:::

## 四、最小示例：先算线程预算

下面这段程序不测任何东西，只做一件事——把“线程数该是多少”和“要花多少栈”算出来。它比任何压测都先到位，因为算完你就知道该不该继续。

```cpp
// thread_budget.cpp — clang++ -std=c++23 -O2 thread_budget.cpp -o thread_budget.exe
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>

namespace {

struct Profile {
    const char* name;
    double cpu_us;       // 每个任务真正占 CPU 的时间
    double blocking_us;  // 每个任务阻塞等待的时间
};

// 阻塞型任务的经验公式：线程数 ≈ 核数 × (1 + 阻塞时间 / CPU 时间)
unsigned recommend_threads(const Profile& p, unsigned cores) {
    const double ratio = (p.cpu_us + p.blocking_us) / std::max(p.cpu_us, 0.001);
    const double raw = static_cast<double>(cores) * ratio;
    return static_cast<unsigned>(std::clamp(std::ceil(raw), 1.0, 4096.0));
}

}  // namespace

int main() {
    constexpr unsigned kCores = 20;                     // i7-13650HX：20 个逻辑核
    constexpr std::size_t kStackReserve = 1024 * 1024;  // Windows 默认 1 MiB 栈保留
    const Profile profiles[] = {
        {"纯计算", 1000.0, 0.0},
        {"9:1 计算/阻塞", 900.0, 100.0},
        {"1:1 计算/阻塞", 500.0, 500.0},
        {"1:9 计算/阻塞", 100.0, 900.0},
        {"纯阻塞（数据库查询）", 100.0, 9900.0},
    };

    std::printf("%-22s %10s %10s\n", "任务画像", "建议线程", "栈保留");
    for (const auto& p : profiles) {
        const unsigned threads = recommend_threads(p, kCores);
        const double reserve_mib = static_cast<double>(threads * kStackReserve) / (1024.0 * 1024.0);
        std::printf("%-22s %10u %8.0f MiB\n", p.name, threads, reserve_mib);
    }
    return 0;
}
```

```text
任务画像           建议线程  栈保留
纯计算                      20       20 MiB
9:1 计算/阻塞              23       23 MiB
1:1 计算/阻塞              40       40 MiB
1:9 计算/阻塞             200      200 MiB
纯阻塞（数据库查询）       2000     2000 MiB
```

读法：纯计算 20 个线程就够了，加到 40 个只会让尾延迟变差；而“纯阻塞”画像给出的 2000 线程，意味着 2 GiB 栈保留和 2000 个调度实体——这个数字本身就是警告：**该换异步 IO 或协程了，而不是继续加线程**。

公式只处理“等待可重叠”的理想情况。它给出的是**上限**：真实系统里还要受下游容量、连接池大小、内存和调度延迟约束。

## 五、锁竞争：并发的隐形税

这段程序让 N 个线程各做 100 万次自增，分别用三种方式：共享原子变量、共享互斥量保护、线程本地变量。

```cpp
// scaling.cpp — clang++ -std=c++23 -O2 scaling.cpp -o scaling.exe
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using clock_type = std::chrono::steady_clock;

constexpr std::uint64_t kOpsPerThread = 1'000'000;

double ns_per(clock_type::duration d, std::uint64_t ops) {
    return std::chrono::duration<double, std::nano>(d).count() / static_cast<double>(ops);
}

template <class T>
inline void keep(T& value) {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+r"(value) : : "memory");
#else
    volatile T sink = value;
    (void)sink;
#endif
}

template <class Body>
clock_type::duration timed(unsigned threads, Body&& body) {
    std::vector<std::thread> pool;
    pool.reserve(threads);
    const auto t0 = clock_type::now();
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back(body, t);
    }
    for (auto& th : pool) {
        th.join();
    }
    return clock_type::now() - t0;
}

}  // namespace

int main() {
    for (unsigned threads : {1u, 2u, 4u, 8u, 16u, 32u}) {
        const std::uint64_t total = kOpsPerThread * threads;

        std::atomic<std::uint64_t> shared{0};
        const auto d_atomic = timed(threads, [&] (unsigned) {
            for (std::uint64_t i = 0; i < kOpsPerThread; ++i) {
                shared.fetch_add(1, std::memory_order_relaxed);
            }
        });

        std::mutex m;
        std::uint64_t guarded = 0;
        const auto d_mutex = timed(threads, [&] (unsigned) {
            for (std::uint64_t i = 0; i < kOpsPerThread; ++i) {
                const std::lock_guard lk(m);
                ++guarded;
            }
        });

        std::vector<std::uint64_t> local(threads, 0);
        const auto d_local = timed(threads, [&] (unsigned t) {
            std::uint64_t acc = 0;
            for (std::uint64_t i = 0; i < kOpsPerThread; ++i) {
                acc += i;
                keep(acc);
            }
            local[t] = acc;
        });

        std::uint64_t merged = 0;
        for (auto v : local) {
            merged += v;
        }

        std::printf("%2u threads | atomic %7.2f | mutex %7.2f | private %6.2f ns/op\n", threads,
                    ns_per(d_atomic, total), ns_per(d_mutex, total), ns_per(d_local, total));
        if (merged == 0) {
            std::printf("unreachable\n");
        }
    }
    return 0;
}
```

本机输出（每列是“每次操作”的摊薄成本，注意分母已经包含所有线程的 100 万次操作）：

```text
 1 threads | atomic    4.65 | mutex   13.00 | private   0.35 ns/op
 2 threads | atomic    6.85 | mutex   12.99 | private   0.22 ns/op
 4 threads | atomic    9.45 | mutex   16.89 | private   0.18 ns/op
 8 threads | atomic    9.64 | mutex   27.39 | private   0.11 ns/op
16 threads | atomic   11.98 | mutex   57.78 | private   0.07 ns/op
32 threads | atomic   12.13 | mutex   64.84 | private   1.56 ns/op
```

三条结论：

- **线程越多，单次同步越贵**。原子从 4.65 ns 涨到 12.13 ns（2.6 倍），互斥量从 13 ns 涨到 64.84 ns（5 倍）。原因是缓存行要在核之间来回搬，加上排队与唤醒。
- **吞吐仍然在涨，但远低于线性**。16 线程的总耗时 = 1600 万次 × 11.98 ns ≈ 191 ms，而单线程干完同样 1600 万次只要 1600 万 × 4.65 ns ≈ 74 ms。**16 个线程比 1 个线程慢 2.6 倍**——线程都在跑，但都在等同一行缓存，这就是“伪并行”。
- **私有变量的那一列几乎平坦**（0.07–0.35 ns/op），说明“把共享写改成每线程私有 + 最后合并”往往是投入产出比最高的一步优化。32 线程时它跳到 1.56 ns，正好是线程数超过 20 个逻辑核之后出现的排队与降频信号。

::: tip 实践建议
看到“加线程不加吞吐”，第一件事不是调线程数，而是回答：**这些线程在写同一块内存吗？** 是，就分片；不是，就看下一个瓶颈（带宽、IO、下游）。
:::

## 六、四种替代方案

| 方案 | 什么时候用 | 怎么做 | 代价 |
| --- | --- | --- | --- |
| 批处理 batching | 大量小任务；可接受几十毫秒的延迟 | 攒够一批再处理，把 N 次锁/系统调用变成 1 次 | 增加延迟，需要背压与批量上限 |
| 事件循环 event loop | 大量并发连接、每连接状态少 | 少量线程 + 非阻塞 IO + 回调/协程 | 一个慢 handler 阻塞全循环；CPU 密集任务要另派线程 |
| 任务库 task library | CPU 密集、任务有依赖、需要负载均衡 | oneTBB / Taskflow / `std::execution`，固定工作线程 | 学习与调试成本，调度不可控 |
| 协程 coroutine | 异步逻辑复杂、希望用同步写法表达 | C++20 协程 + 异步 IO 库（Asio 等） | 帧分配、生态不成熟、栈回溯不友好 |

- **批处理**：把 2000 次/s 的单条写入改成每 5 ms 提交 200 条，锁和系统调用次数直接降两个数量级。代价是延迟从“立即”变成“最多 5 ms”，必须配背压，否则队列会无限增长。
- **事件循环**：一个线程可以扛住上万个连接，因为等待由内核的 epoll/IOCP 管理，不需要每连接一个线程。前提是所有回调都短小；任何同步阻塞调用都必须挪走（丢给线程池）。
- **任务库**：把“开多少线程”交给运行时，你只表达任务与依赖。work-stealing 让负载自动均衡，代价是调度不可控、绑核与 NUMA 需要额外配置。
- **协程**：让异步代码读起来像同步代码，注册回调的嵌套消失。它不减少等待，只减少“表达等待”的成本；帧分配与调试体验是主要代价。

## 七、一次重构前后的对照

一个典型的“每请求一线程 + 每请求一次同步写”的服务：

| 指标 | 之前：每请求 `std::thread` | 之后：4 个 IO 线程 + 1 个批量写线程 |
| --- | --- | --- |
| 2000 QPS 下的线程创建 | 2000 次/s，约 10% CPU | 0 次 |
| 每次写入的开销 | 一次锁 + 一次系统调用 | 每 5 ms 一次批量提交 |
| 1000 个并发连接的内存 | 1000 × 1 MiB 栈保留 | 4 × 1 MiB + 连接状态 |
| 尾延迟来源 | 调度延迟、线程创建抖动 | 批量窗口（≤ 5 ms） |
| 调试方式 | 无法复现时序 | 单线程逻辑可单测 |

```text
之前：请求 ──► 新建线程 ──► 处理 ──► 加锁写 ──► 销毁线程
      2000/s   50 µs        2 ms     0.1 ms

之后：请求 ──► 队列 ──► 4 个 IO 线程处理 ──► 批量队列 ──► 每 5 ms 一次写
      2000/s   内存排队     无创建开销          200 条/批
```

## 八、可调试性：最容易被忽略的成本

- **交错空间爆炸**。两个线程各有 $m$ 步，交错方式有 $\binom{2m}{m}$ 种，$m=10$ 时就超过 18 万种；四个线程基本无法穷举。bug 从“必现”变成“每周一次”。
- **断点会改变时序**。在 Windows 上断点默认停整个进程，多线程 bug 一停就消失；`rr` 这类记录回放工具在 Windows 上不可用。
- **检测工具都改变时序**。TSan 让程序慢 5–20 倍，很多竞态因此不再出现；它只能报告“实际执行到的”路径。
- **日志也是同步点**。给热路径加日志，本身就把锁竞争和缓存行为改了——你观测到的系统已经不是要观测的系统。
- **崩溃现场难读**。多线程栈里通常只有一个线程崩，其他线程的状态早已飘走。

推论很实际：**能用单线程验证的逻辑，就别放进多线程**。把业务逻辑写成纯函数或单线程状态机，外层再用线程/事件循环驱动，是同时降低并发 bug 与调试成本的唯一稳定做法。

## 九、什么时候可以开线程

反过来，满足下面五条时，开线程是对的：

1. 任务粒度远大于 40–80 µs 的创建成本——经验阈值是 ≥ 1 ms；或者线程是长期存在的。
2. 线程数 ≈ 物理核数（本机 14），而不是逻辑核数或“核数 × 2”。
3. 共享状态可以按线程分片，热路径上不需要全局锁。
4. 有明确的停止/取消语义（`std::jthread` + `stop_token`，或显式停止标志）。
5. 你绑核之后能复现自己的性能数字，而不是靠“感觉快了”。

## 十、小结

- 开线程前先问五个问题：线程数、阻塞、锁竞争、内存放大、可调试性。
- 线程的成本是固定成本：栈、内核对象、调度、缓存冷启动；线程数超过核数后，这些成本直接进 p99。
- 本地私有累加是最便宜的并行；共享原子次之；共享互斥量在 16 线程时已是 5 倍于单线程的价格。
- 四种替代方案各有明确的适用面：批处理省调用、事件循环省线程、任务库省调度、协程省代码结构。
- 最后一句话：**并发是手段，不是目标**。先算账，再决定要不要开线程——账单在[成本模型](./cost-model)里。
