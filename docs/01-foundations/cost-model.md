---
title: 并发的成本模型
description: 线程创建、上下文切换、系统调用、原子操作、缓存与跨 NUMA 访存的量级表，以及一套可复现的 std::chrono 测量方法与噪声清单。
---

# 并发的成本模型

<span class="chapter-meta">01 / FOUNDATIONS · 约 18 分钟</span>

结论：**并发原语的单价横跨五个数量级——从 1 ns 的 L1 命中到 40–80 µs 的线程创建**。判断“要不要开线程、要不要加锁”不需要精确数字，只需要知道自己站在哪个量级上做交换。这一页给出六类操作的量级表、两段可直接编译运行的 `std::chrono` 测量程序，以及为什么你测出来的数会和我差一倍。

先定一条纪律：下面的数字都是**量级**，标注了条件；任何一次单独运行都可能偏离 30% 以上。真正属于你的数字，只能在你的机器、你的编译选项、你的绑核方案下测出来。

## 一、量级表

测量条件：i7-13650HX（6 P-core + 8 E-core，14 物理核 / 20 逻辑核，24 MB L3，单 NUMA 节点）、Windows 11、MSYS2 clang64 clang 22.1.3、`-std=c++23 -O2`、**未绑核**，取多次运行中的典型值。Linux 与文献值一列用于对照，不作为本机结论。

| 操作 | 文献/跨平台量级 | 本机实测 | 主要成本来源 |
| --- | --- | --- | --- |
| 线程创建 + 销毁 | 10–100 µs | 40–80 µs（空线程，创建后立即 join；同机不同负载可差 2 倍） | 内核调度实体、栈保留、TLS/调度器登记、两次态切换 |
| 批量创建线程（不立即回收） | 5–40 µs/个 | 15–18 µs/个 | 同上，但创建过程可重叠 |
| 内核线程切换（一次交接） | 0.3–2 µs（Linux 常见 1–3 µs） | 0.4–0.5 µs | 态切换、寄存器保存、调度器、缓存冷启动 |
| 两个正在自旋的核之间移交一行缓存 | 30–80 ns | 35–40 ns | 缓存一致性协议，不是调度 |
| 系统调用 | Linux 50–300 ns，Windows 0.3–1.5 µs | `yield` 约 70–80 ns（下界） | 特权级切换、参数校验、用户内存探测 |
| 无竞争原子 RMW（`fetch_add`） | 5–20 ns | 4–12 ns | 缓存行独占（M 状态）、内存屏障 |
| 普通整数加法（寄存器内） | 0.2–0.5 ns | 0.2–0.3 ns | 流水线，不访问内存 |
| L1 随机访问（16 KiB 工作集） | 1–2 ns（4–5 周期） | 1.1 ns | 缓存命中 |
| L2 随机访问（256 KiB） | 3–8 ns（12–20 周期） | 2.9 ns | 缓存命中 |
| L3 随机访问（4 MiB） | 10–30 ns（40–70 周期） | 14–24 ns | L3 命中 + 跨核争用 |
| 本地 DRAM 随机访问（64 MiB） | 60–120 ns | 100–104 ns | 内存访问 + TLB 未命中 |
| 跨 NUMA 节点访问 | 本地延迟的 1.4–2 倍 | 未测（本机单节点） | 片间互联链路（UPI / Infinity Fabric） |
| 互斥量加锁+解锁（无竞争） | 15–30 ns | 13 ns | 原子指令 + 分支 |
| 互斥量加锁+解锁（16 线程争用） | 50–500 ns | 58–65 ns | 排队、唤醒、缓存行来回搬 |

读这张表最容易犯的错，是把“本机实测”当成精确值。同一台机器上，L3 那一行我先后测到 14.4 ns 和 24.5 ns，差 70%——原因见第五节。

## 二、钱花在哪：逐项拆解

### 线程创建

`std::thread` 在 Windows 上最终走到 `NtCreateThreadEx`：内核分配执行体对象与内核栈（几十 KiB 非分页内存），进程保留一块栈虚拟地址（默认 1 MiB），运行时初始化 TLS 槽位与异常处理链，调度器把新线程挂进就绪队列；销毁时还要等它真正退出并回收句柄。所以你测到的是 40–80 µs，不是“复制一份代码”。

这条数字的直接推论：**线程是长期资源，不是请求级资源**。一个请求处理 2 ms 的服务，如果每请求开一个线程，光创建就吃掉 2–4% 的 CPU，还要加上调度的抖动。

### 上下文切换

触发条件只有三类：时间片用完、主动阻塞（锁、条件变量、同步 IO）、被更高优先级抢占。Windows 的时间片在几十毫秒量级，随电源策略和前台/后台状态变化；也就是说，一个纯计算线程**很少**被时间片打断，真正频繁发生的切换来自阻塞与唤醒。

切换本身的指令不多，贵在三处：两次特权级往返、寄存器与 FPU/SIMD 状态保存、以及切换之后的缓存与 TLB 冷启动。第三项没有出现在任何“保存上下文”的清单里，却往往占大头。

### 系统调用

一次系统调用至少两次特权级切换，内核还要校验参数、可能探测用户内存。它的价格高度依赖具体调用：`GetCurrentThreadId` 这类可能在用户态完成，几十纳秒；一次真正的文件读写是微秒起步，还包含块设备或网络往返。**不要在小循环里做系统调用**，也不要用系统调用去测系统调用。

### 原子与缓存

一次无竞争的 `fetch_add` 约 20 个周期：`lock` 前缀让缓存行进入独占状态，即使没有别的核竞争，也要走一遍一致性协议。有竞争时它会退化成“缓存行 ping-pong”——每次交接 30–80 ns，N 个线程抢同一行，吞吐随核数**下降**。

缓存那头更简单：L1 命中约 4–5 个周期，L2 约 12–20 个，L3 约 40–70 个，本地 DRAM 80–120 ns。注意这里的“L3”指命中，而随机访问大工作集时你测到的是“L3 未命中 + 页表遍历”，两者能差 5 倍。

### 跨 NUMA

本机是单 NUMA 节点，跨节点访存在这里测不出来。典型双路机器上，远端内存的延迟是本地 1.4–2 倍，带宽还要过片间链路。判断方法留给 [NUMA 章节](/06-numa/)，这里只需要记住量级：**一次远端 miss 抵得上五十次 L1 命中**。

## 三、完整示例：测线程创建与切换

```cpp
// create_switch.cpp — clang++ -std=c++23 -O2 create_switch.cpp -o create_switch.exe
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using clock_type = std::chrono::steady_clock;

void report(const char* label, clock_type::duration d, std::uint64_t ops) {
    const double ns = std::chrono::duration<double, std::nano>(d).count();
    const double ms = std::chrono::duration<double, std::milli>(d).count();
    std::printf("%-32s %10.1f ns/op %10.2f ms total\n", label, ns / static_cast<double>(ops), ms);
}

// 1) 串行地创建 + join 一个空线程
void bench_create_join(unsigned n) {
    const auto t0 = clock_type::now();
    for (unsigned i = 0; i < n; ++i) {
        std::thread t([] {});
        t.join();
    }
    report("create+join (serial)", clock_type::now() - t0, n);
}

// 2) 一次性创建 n 个线程，再统一 join
void bench_create_batch(unsigned n) {
    std::vector<std::thread> pool;
    pool.reserve(n);
    const auto t0 = clock_type::now();
    for (unsigned i = 0; i < n; ++i) {
        pool.emplace_back([] {});
    }
    const auto t1 = clock_type::now();
    for (auto& t : pool) {
        t.join();
    }
    const auto t2 = clock_type::now();
    report("create (batch)", t1 - t0, n);
    report("join   (batch)", t2 - t1, n);
}

// 3) 自旋交接：一个 round-trip = 两次“交出 CPU 再拿回来”
void bench_spin_pingpong(std::uint64_t rounds) {
    struct alignas(64) Slot {
        std::atomic<int> turn{0};
    };
    Slot slot;
    std::thread worker([&] {
        for (std::uint64_t i = 0; i < rounds; ++i) {
            while (slot.turn.load(std::memory_order_acquire) != 1) {
            }
            slot.turn.store(0, std::memory_order_release);
        }
    });
    const auto t0 = clock_type::now();
    for (std::uint64_t i = 0; i < rounds; ++i) {
        slot.turn.store(1, std::memory_order_release);
        while (slot.turn.load(std::memory_order_acquire) != 0) {
        }
    }
    const auto d = clock_type::now() - t0;
    worker.join();
    report("handoff round-trip (spin)", d, rounds);
}

// 4) 条件变量交接：包含一次真实的阻塞与唤醒
void bench_cv_pingpong(std::uint64_t rounds) {
    std::mutex m;
    std::condition_variable cv;
    int turn = 0;
    std::thread worker([&] {
        for (std::uint64_t i = 0; i < rounds; ++i) {
            std::unique_lock lk(m);
            cv.wait(lk, [&] { return turn == 1; });
            turn = 0;
            lk.unlock();
            cv.notify_one();
        }
    });
    const auto t0 = clock_type::now();
    for (std::uint64_t i = 0; i < rounds; ++i) {
        std::unique_lock lk(m);
        turn = 1;
        lk.unlock();
        cv.notify_one();
        lk.lock();
        cv.wait(lk, [&] { return turn == 0; });
    }
    const auto d = clock_type::now() - t0;
    worker.join();
    report("handoff round-trip (cv)", d, rounds);
}

// 5) 主动让出时间片：Windows 上会走 SwitchToThread
void bench_yield(unsigned n) {
    const auto t0 = clock_type::now();
    for (unsigned i = 0; i < n; ++i) {
        std::this_thread::yield();
    }
    report("std::this_thread::yield", clock_type::now() - t0, n);
}

}  // namespace

int main() {
    std::printf("hardware_concurrency = %u\n", std::thread::hardware_concurrency());
    bench_create_join(1000);
    bench_create_batch(256);
    bench_spin_pingpong(200'000);
    bench_cv_pingpong(20'000);
    bench_yield(100'000);
    return 0;
}
```

本机连续两次运行：

```text
hardware_concurrency = 20
create+join (serial)                47412.7 ns/op      47.41 ms total
create (batch)                      14830.9 ns/op       3.80 ms total
join   (batch)                      12384.0 ns/op       3.17 ms total
handoff round-trip (spin)              73.2 ns/op      14.63 ms total
handoff round-trip (cv)               918.2 ns/op      18.36 ms total
std::this_thread::yield                75.1 ns/op       7.51 ms total

create+join (serial)                43722.3 ns/op      43.72 ms total
create (batch)                      16994.5 ns/op       4.35 ms total
join   (batch)                      16376.6 ns/op       4.19 ms total
handoff round-trip (spin)              69.8 ns/op      13.96 ms total
handoff round-trip (cv)               844.1 ns/op      16.88 ms total
std::this_thread::yield                75.7 ns/op       7.57 ms total
```

### 怎么读这六行

1. **`create+join` 43–77 µs 是“造一个线程再拆掉”的全价**；批量创建稳定在 15–18 µs，说明创建过程本身可以和其他线程重叠。优化热路径时该关心后者，估算“每请求一线程”的开销时该关心前者（因为请求是一个接一个来的）。写这一页时我在同一台机器上重跑，这一行从 43 µs 一路涨到 77 µs——因为当时另一个构建正在跑。这不是程序问题，是测量条件问题。
2. **`handoff (spin)` 约 70 ns 是 round-trip（两次交接），单向 35 ns —— 这不是上下文切换**。两个线程都没有让出 CPU，测的是缓存行在两个核之间来回搬的时间。如果你测出的“切换成本”只有几十纳秒，先怀疑自己测的是这个。
3. **`handoff (cv)` 约 0.85–0.92 µs 是 round-trip，单向约 0.45 µs**。这才是“阻塞一个线程、再唤醒它”的完整价格：两次态切换、调度器选人、唤醒后重新竞争互斥量、缓存冷启动。
4. **`yield` 75 ns** 不代表切换便宜，而是“没有别的线程要跑时立刻回来”的下界。它说明 Windows 上轻量内核调用可以是亚微秒级，但那已经是 DRAM 访问的 1/1.3，仍然是 L1 命中的 75 倍。
5. **把价格换算成占比**：一个请求 2 ms 计算、2000 QPS，若每请求开线程，50 µs × 2000 = 100 ms/s ≈ 10% 的 CPU 花在建线程上；改用 20 个长期线程的池，这部分摊到接近 0。

## 四、第二个示例：缓存阶梯与原子

只有“线程多少钱”不够，还得知道“一次访存多少钱”，否则无法判断切换后的冷启动有多贵。

```cpp
// latency_ladder.cpp — clang++ -std=c++23 -O2 latency_ladder.cpp -o latency_ladder.exe
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <numeric>
#include <random>
#include <vector>

namespace {

using clock_type = std::chrono::steady_clock;

double ns_per(clock_type::duration d, std::uint64_t ops) {
    return std::chrono::duration<double, std::nano>(d).count() / static_cast<double>(ops);
}

// 阻止编译器把纯计算的循环删掉或常量折叠
template <class T>
inline void keep(T& value) {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+r"(value) : : "memory");
#else
    volatile T sink = value;
    (void)sink;
#endif
}

void bench_atomic() {
    constexpr std::uint64_t kOps = 50'000'000;

    std::uint64_t plain = 0;
    auto t0 = clock_type::now();
    for (std::uint64_t i = 0; i < kOps; ++i) {
        plain += i;
        keep(plain);
    }
    const auto d_plain = clock_type::now() - t0;

    std::atomic<std::uint64_t> counter{0};
    t0 = clock_type::now();
    for (std::uint64_t i = 0; i < kOps; ++i) {
        counter.fetch_add(i, std::memory_order_relaxed);
    }
    const auto d_atomic = clock_type::now() - t0;

    std::printf("plain add   %7.2f ns/op (%llu)\n", ns_per(d_plain, kOps),
                static_cast<unsigned long long>(plain));
    std::printf("fetch_add   %7.2f ns/op (%llu)\n", ns_per(d_atomic, kOps),
                static_cast<unsigned long long>(counter.load(std::memory_order_relaxed)));
}

// 指针追逐：构造一条随机环，让每次访问都依赖上一次的结果
void bench_pointer_chase(const char* label, std::size_t bytes) {
    const std::size_t n = bytes / sizeof(std::size_t);
    auto buffer = std::make_unique<std::size_t[]>(n);
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::mt19937_64 rng(0xC0FFEE);
    std::shuffle(order.begin(), order.end(), rng);
    for (std::size_t i = 0; i < n; ++i) {
        buffer[order[i]] = order[(i + 1) % n];
    }

    constexpr std::uint64_t kHops = 10'000'000;
    std::size_t idx = order[0];
    std::uint64_t sink = 0;
    const auto t0 = clock_type::now();
    for (std::uint64_t i = 0; i < kHops; ++i) {
        idx = buffer[idx];
        sink += idx;
    }
    const auto d = clock_type::now() - t0;
    std::printf("%-6s %7zu KiB %8.2f ns/hop (sink=%llu)\n", label, bytes / 1024,
                ns_per(d, kHops), static_cast<unsigned long long>(sink));
}

}  // namespace

int main() {
    bench_atomic();
    bench_pointer_chase("L1", 16ull * 1024);
    bench_pointer_chase("L2", 256ull * 1024);
    bench_pointer_chase("L3", 4ull * 1024 * 1024);
    bench_pointer_chase("DRAM", 64ull * 1024 * 1024);
    return 0;
}
```

本机两次运行：

```text
plain add      0.28 ns/op (1249999975000000)
fetch_add      3.93 ns/op (1249999975000000)
L1          16 KiB     1.10 ns/hop (sink=10235001400)
L2         256 KiB     2.89 ns/hop (sink=163836210495)
L3        4096 KiB    24.45 ns/hop (sink=2621482882915)
DRAM     65536 KiB   104.47 ns/hop (sink=41947489133195)

plain add      0.22 ns/op (1249999975000000)
fetch_add      3.92 ns/op (1249999975000000)
L1          16 KiB     1.07 ns/hop (sink=10235001400)
L2         256 KiB     2.90 ns/hop (sink=163836210495)
L3        4096 KiB    14.42 ns/hop (sink=2621482882915)
DRAM     65536 KiB   100.65 ns/hop (sink=41947489133195)
```

四件必须注意的事：

- **`plain add` 0.2 ns 和 `fetch_add` 3.9 ns 差 20 倍**。前者依赖 `keep()` 这个编译器屏障才没被整体删掉；去掉它，你会得到 `0.00 ns/op`——这就是“测了个寂寞”的典型来源。
- **L3 那一行两次差 70%**（14.4 vs 24.5 ns）。未绑核时线程会在 6 个 P-core 和 8 个 E-core 之间迁移，E-core 的 L3 延迟更高、频率更低；后台进程也会抢 L3。**这就是为什么不能把量级写成精确结论。**
- **DRAM 的 100 ns 里含着 TLB 未命中**。64 MiB 随机访问会踩到 16384 个 4 KiB 页，远超 TLB 覆盖范围，每次访问附带一次页表遍历。同一次运行里，4 MiB 工作集只有 14 ns——同样是“随机访问”，差 7 倍，差别全部来自工作集大小。
- **`fetch_add` 单线程就已 4 ns 起**，16 线程抢同一行会涨到 58 ns/op 以上（见[什么时候不该开线程](./when-not-to-thread)）。原子不是“比锁快”，只是“在无竞争时快”。

## 五、测量条件与噪声

这一段比代码重要。同样的程序，换一个条件就能得到两倍的差异。

| 噪声源 | 症状 | 处理方式 |
| --- | --- | --- |
| 未绑核 / 线程迁移 | 同一程序两次差 2 倍；L3 延迟忽高忽低 | 绑到固定核（`SetThreadAffinityMask` / `SetThreadIdealProcessorEx`） |
| P-core 与 E-core 混跑 | 8 线程加速比 6.5x 而非 8x；单线程延迟不稳 | 只绑 P-core，或按核类型分别报告 |
| 频率与电源策略 | 笔记本插电/电池差一倍；长时间跑掉到基频 | 记录电源计划，固定负载时长，报告频率 |
| 计时器分辨率 | `sleep_for(50ms)` 实际 61 ms | 用 `steady_clock` 计间隔；需要精确等待时用自旋或高精度定时器 |
| 计时开销 | 循环里每次取样，测出来的是 `now()` 的价格 | 只在外层计时，循环内累积 |
| 编译优化 | `0.00 ns/op`；循环被向量化/删除 | 加编译器屏障、输出累积结果、对比 `-O2` 与 `-O3` |
| 首次运行 | 第一次包含缺页、页表建立、分支预测器冷启动 | 丢弃第一次，至少重复 5 次取中位数 |
| 统计方式 | 平均值掩盖长尾 | 报告 p50/p99，说明样本数 |
| 环境 | 虚拟机 CPU 配额、容器 quota、其他进程 | 记录机器状态；结论只在同环境成立 |

::: danger 别把量级当结论
“上下文切换是 0.4 µs”这句话在另一台机器、另一种负载下可能变成 3 µs。写进设计文档时请带上条件：`i7-13650HX / Windows 11 / -O2 / 未绑核 / 多次取中位数`。没有条件的性能数字，等于没有数字。
:::

## 六、把成本写进预算

| 场景 | 单次成本 | 频率 | 占总时间 |
| --- | --- | --- | --- |
| 每请求建一个线程（2 ms 处理） | 50 µs | 2000 次/s | ≈ 10% CPU |
| 线程池 + 每请求一次条件变量唤醒 | 0.9 µs | 2000 次/s | ≈ 0.18% |
| 每次日志一次 `fetch_add` 计数 | 4 ns | 1 000 000 次/s | ≈ 0.4% |
| 每次请求一次全局互斥量（16 线程争用） | 60 ns | 2000 次/s | ≈ 0.01% |
| 每 10 ms 调一次 `sleep_for(1ms)` 做轮询 | 实际约 15.6 ms | 100 次/s | 毫秒级延迟目标直接失效 |

这张表的用法：**先算占比，再决定优化谁**。占比低于 1% 的项，优化它得到的收益会被噪声吞掉。

## 七、陷阱

1. 用 `high_resolution_clock` 测间隔——在 GCC 的 libstdc++ 里它是 `system_clock` 的别名，可能因校时而回跳。用 `steady_clock`。
2. 在测量循环里加计时器，测出来的主要是计时器的价格。
3. 只测一次就下结论；或者只跑最好的一次（best-of-N）然后当典型值。
4. 在 `-O0` 下测性能。调试构建的数字和发布构建没有任何可比性。
5. 在没有竞争的机器上测锁，然后说“锁很便宜”。
6. 用平均值汇报尾延迟敏感的系统。

## 八、小结

- 并发成本横跨五个数量级：线程创建 40–80 µs，切换 0.4–2 µs，系统调用 0.1–1.5 µs，原子 4–12 ns，L1 1 ns，DRAM 100 ns，跨 NUMA 再乘 1.4–2。
- 自旋交接测到的 70 ns 是缓存行在核间搬运，条件变量交接测到的 0.9 µs 才是“让出 + 唤醒”。
- 所有数字都必须带条件；同一台机器上 L3 项两次运行差 70% 是正常现象。
- 用 `steady_clock` + 编译器屏障 + 重复取中位数，是最低限度的可信测量流程。
- 先算占比再优化。下一步：[什么时候不该开线程](./when-not-to-thread)，把这些数字变成一张决策清单。
