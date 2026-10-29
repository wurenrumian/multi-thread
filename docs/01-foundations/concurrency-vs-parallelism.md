---
title: 并发不是并行
description: 并发是结构、并行是执行；Amdahl 定律的适用边界，以及 I/O 密集与 CPU 密集任务的收益差异。
---

# 并发不是并行

<span class="chapter-meta">01 / FOUNDATIONS · 约 15 分钟</span>

这三句话是本页的全部结论：**并发（concurrency）是让多个任务在时间上重叠的程序结构，并行（parallelism）是让多条指令流在同一时刻真正执行**。等待型的任务靠并发就能拿到接近线性的收益，计算型的任务只能拿到“物理核数”级别的收益——本机 8 线程跑计算密集任务，加速比是 6.5–7.3 倍，不是 8 倍。Amdahl 定律只描述“问题规模固定、串行比例不变”的那一种情形，用它预测带有阻塞的程序会得到完全相反的结论。

## 一、四个词，四件事

工程讨论里最贵的误解，是把这几个词当同义词用。

| 词 | 定义 | 由什么决定 | 收益上限 | 用错时的症状 |
| --- | --- | --- | --- | --- |
| 并发 concurrency | 多个未完成的任务在时间上重叠推进 | 程序结构（事件循环、状态机、线程） | 由“等待时间”决定，可以远超核数 | 任务互相等待、队头阻塞 |
| 并行 parallelism | 同一时刻多条指令流在多颗核上执行 | 硬件物理核数 | 物理核数，且受带宽限制 | 加线程不加吞吐、频率下降 |
| 异步 asynchronous | 发起者不等结果，结果稍后交回 | API 设计（回调、future、await） | 与核数无关，单线程也能异步 | 回调地狱、状态散落 |
| 并行度 parallel degree | 某一瞬间真正在执行的指令流数 | 调度器 + 任务数 + 依赖关系 | $\min(\text{核数}, \text{可并行任务数})$ | 线程很多，但都在等同一把锁 |

一句话区分：**并发可以在一颗核上用时间分片实现，并行必须有多颗核**。反过来，并行是并发的一种实现方式，不是唯一一种——事件循环、协程、异步 IO 都是并发，却完全不并行。

## 二、并发为什么能掩盖等待

时间线画出来就清楚了。假设两个任务，各需要 1 ms 计算 + 9 ms 等待：

```text
串行执行：
  A: |算 1ms|====== 等 9ms ======|   B: |算 1ms|====== 等 9ms ======|
  墙钟时间 ≈ 20 ms，CPU 忙 2 ms（利用率 10%）

并发执行（两个任务交替推进）：
  A: |算 1ms|====== 等 9ms ======|
  B:          |算 1ms|====== 等 9ms ======|
  墙钟时间 ≈ 11 ms，CPU 仍然只忙 2 ms（利用率 18%）
```

关键在最后一行：**并发没有让 CPU 多干活，只是把空闲时间填上了**。所以等待占比越高，并发的收益越接近“任务数”；计算占比越高，收益越接近“核数”。这就是 I/O 密集和 CPU 密集必须分开讨论的原因。

## 三、Amdahl 定律：一个只对固定规模成立的公式

设串行部分占总工作量的比例为 $s$，用 $n$ 个执行单元，理想加速比为：

$$S(n) = \frac{1}{s + \dfrac{1-s}{n}}$$

下面是程序算出来的表（8 列分别是 1、2、4、8、16、20、32、64 个执行单元）：

```text
  serial       1C       2C       4C       8C      16C      20C      32C      64C
      1%     1.00x     1.98x     3.88x     7.48x    13.91x    16.81x    24.43x    39.26x
      5%     1.00x     1.90x     3.48x     5.93x     9.14x    10.26x    12.55x    15.42x
     10%     1.00x     1.82x     3.08x     4.71x     6.40x     6.90x     7.80x     8.77x
     20%     1.00x     1.67x     2.50x     3.33x     4.00x     4.17x     4.44x     4.71x
     50%     1.00x     1.33x     1.60x     1.78x     1.88x     1.90x     1.94x     1.97x
```

读法：串行比例 5% 时，20 核只有 10.26 倍；串行比例 20% 时，20 核只有 4.17 倍，从 16 核加到 64 核只多 0.7 倍。**当 $s$ 不为零时，核数存在收益天花板，而且天花板比你想的低**。

### 这个公式的适用边界

Amdahl 被滥用得最厉害的地方，是被人当成“预测工具”。它是**上限**，不是预测，而且只在下面这些前提下成立。

1. **问题规模固定（强扩展，strong scaling）**。如果你要做的事本身随机器变大而变大——每天的数据量、更大的模型、更细的网格——该用 Gustafson 的弱扩展视角：$S = s + n(1-s)$，串行部分不随规模增长，加速比可以接近线性。两个公式描述的是两种不同的工程问题：前者是“同样的活更快干完”，后者是“同样的时间干更多活”。
2. **$s$ 是“不可并行”的部分，不是“没写并行”的部分**。真实的 $s$ 包含启动、结果合并、内存分配、日志、锁临界区、以及**没有被重叠的等待**。而且 $s$ 常常随线程数变大：锁竞争、缓存行争用、内存带宽饱和都会让“并行部分”自身的效率下降。所以实测曲线通常比 Amdahl 更早变平，甚至下弯。
3. **假设每颗核一样快**。混合架构（P-core + E-core）、睿频、温度墙都会破坏这个假设。本机 i7-13650HX 是 6 个 P-core + 8 个 E-core（14 物理核、20 逻辑核），8 个线程里必定有几个落在 E-core 上，于是 8 线程只拿到 6.5–7.3 倍。
4. **忽略共享资源**。L3、内存控制器、TLB、UPI 链路都是共享的。当一个核的带宽需求加起来超过内存子系统，加核会让每个核更慢——这是“扩展性墙”，不是公式能算出来的。
5. **不适用于有阻塞的并发**。Amdahl 只处理 CPU 时间的比例。对 I/O 密集程序，正确的估算对象是“等待能重叠多少”，线程数的经验值是 $N \approx \text{核数} \times \left(1 + \dfrac{T_{\text{等待}}}{T_{\text{计算}}}\right)$，并给它一个上限。用 Amdahl 去算一个 95% 时间在等数据库的程序，会得出“最多 20 倍”的错误悲观结论。
6. **允许出现超线性加速，但先怀疑测量**。工作集被多核共享的 L3 装下、并行化改变了算法复杂度（并行前缀和替代 $O(n\log n)$ 的串行做法）都会带来 $S(n) > n$。看到超线性，先去查缓存和算法，别急着写进汇报。

::: warning 常见陷阱
把 Amdahl 的 $s$ 当成“代码里串行段的百分比”。绝大多数项目的 $s$ 是**测出来的**：固定输入，跑 1/2/4/8/16 线程，用 $S(n)$ 反解 $s$。不同输入规模下解出来的 $s$ 不一样，这本身就说明公式的边界到了。
:::

## 四、最小示例：两种任务，同一份代码

程序只做一件事：把 8 个任务分别串行做一遍、并发做一遍，比较墙钟时间。第一组任务是纯 CPU 的 xorshift 迭代，第二组是 `sleep_for(50ms)` 模拟阻塞 IO。

```cpp
// latency_vs_throughput.cpp — clang++ -std=c++23 -O2 latency_vs_throughput.cpp -o lvt.exe
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

using clock_type = std::chrono::steady_clock;
using ms = std::chrono::milliseconds;

double to_ms(clock_type::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

// 纯 CPU 工作：数据全在寄存器里，不碰内存
std::uint64_t crunch(std::uint64_t seed, std::uint64_t rounds) {
    std::uint64_t x = seed | 1u;
    for (std::uint64_t i = 0; i < rounds; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
    }
    return x;
}

// 模拟一次阻塞 I/O：线程睡着，不占 CPU
void fake_io() { std::this_thread::sleep_for(ms(50)); }

template <class Fn>
double run_serial(unsigned tasks, Fn&& fn) {
    const auto t0 = clock_type::now();
    for (unsigned i = 0; i < tasks; ++i) {
        fn(i);
    }
    return to_ms(clock_type::now() - t0);
}

template <class Fn>
double run_parallel(unsigned tasks, Fn&& fn) {
    const auto t0 = clock_type::now();
    std::vector<std::thread> pool;
    pool.reserve(tasks);
    for (unsigned i = 0; i < tasks; ++i) {
        pool.emplace_back([i, &fn] { fn(i); });
    }
    for (auto& t : pool) {
        t.join();
    }
    return to_ms(clock_type::now() - t0);
}

void print_amdahl(const double* fractions, const double* cores, std::size_t n) {
    std::printf("%8s", "serial");
    for (std::size_t c = 0; c < 8; ++c) {
        std::printf("%8.0fC", cores[c]);
    }
    std::printf("\n");
    for (std::size_t f = 0; f < n; ++f) {
        std::printf("%7.0f%%", fractions[f] * 100.0);
        for (std::size_t c = 0; c < 8; ++c) {
            const double p = 1.0 - fractions[f];
            std::printf("%9.2fx", 1.0 / (fractions[f] + p / cores[c]));
        }
        std::printf("\n");
    }
}

}  // namespace

// 两个分支都保留，防止编译器把纯计算整个删掉
void cpu_task(unsigned i) {
    const auto r = crunch(0x9E3779B97F4A7C15ull + i, 40'000'000);
    if (r == 0) {
        std::printf("unreachable\n");
    }
}

void io_task(unsigned) { fake_io(); }

int main() {
    constexpr unsigned kTasks = 8;

    const double cpu_serial = run_serial(kTasks, cpu_task);
    const double cpu_parallel = run_parallel(kTasks, cpu_task);
    const double io_serial = run_serial(kTasks, io_task);
    const double io_parallel = run_parallel(kTasks, io_task);

    std::printf("tasks=%u\n", kTasks);
    std::printf("CPU-bound  serial %8.1f ms  parallel %8.1f ms  speedup %5.2fx\n", cpu_serial,
                cpu_parallel, cpu_serial / cpu_parallel);
    std::printf("I/O-bound  serial %8.1f ms  parallel %8.1f ms  speedup %5.2fx\n", io_serial,
                io_parallel, io_serial / io_parallel);

    const double fractions[] = {0.01, 0.05, 0.10, 0.20, 0.50};
    const double cores[] = {1, 2, 4, 8, 16, 20, 32, 64};
    print_amdahl(fractions, cores, 5);
    return 0;
}
```

本机两次运行的结果（i7-13650HX，clang 22.1.3，`-O2`，Windows 11，未绑核）：

```text
tasks=8
CPU-bound  serial    434.8 ms  parallel     60.0 ms  speedup  7.25x
I/O-bound  serial    485.2 ms  parallel     61.8 ms  speedup  7.85x
...
CPU-bound  serial    446.0 ms  parallel     68.6 ms  speedup  6.50x
I/O-bound  serial    487.8 ms  parallel     64.8 ms  speedup  7.53x
```

三件值得注意的事：

- **`sleep_for(50ms)` 实际睡了约 61 ms**。8 × 61 ≈ 488 ms，和串行的 485–488 ms 吻合。Windows 默认定时器精度是 15.6 ms，`sleep_for` 会被向上取整到下一个 tick：50 ms 变成 4 个 tick（62.5 ms）。这不是 bug，是成本模型的第一个实例——连“等待”都有分辨率。
- **I/O 密集的加速比接近任务数**（7.5–7.9 倍），因为每个任务几乎不占 CPU，8 个线程可以同时睡。
- **CPU 密集的加速比小于 8**（6.5–7.3 倍），因为本机只有 6 个 P-core，8 个线程里有两个被放到 E-core 或与别的线程共享 P-core 的 SMT 兄弟。同一份代码，只因为任务形态不同，加速比差了 20% 以上。

::: tip 实践建议
想知道自己的程序是“等型”还是“算型”，不用猜：跑一次串行版本，比较**总 CPU 时间**与**墙钟时间**。比值（CPU 利用率）低于 50%，说明大部分时间在等，并发有戏；接近 100%，说明计算已经打满一颗核，只能靠核数、SIMD 或改算法。
:::

## 五、I/O 密集与 CPU 密集：一张对照表

| 维度 | I/O 密集 | CPU 密集 |
| --- | --- | --- |
| 典型任务 | 网关转发、数据库查询、文件读写、RPC 聚合 | 压缩、加解密、矩阵运算、仿真、序列化 |
| 瓶颈在哪 | 等待（延迟）与并发连接数 | 算力、缓存容量、内存带宽 |
| 有用的并发度 | 可以远超核数，取决于 fd、内存与下游容量 | 约等于物理核数 |
| 首选模型 | 事件循环、异步 IO、协程 | 线程池、任务库、SIMD |
| 线程数经验值 | $N \approx \text{核数} \times (1 + T_{\text{等待}}/T_{\text{计算}})$，并设上限 | $N \approx$ 物理核数 |
| 增加线程的后果 | 吞吐上升，直到 IO 或内存耗尽 | 超过核数后吞吐持平或下降，尾延迟变差 |
| 该盯的指标 | p99 延迟、队列深度、连接数、下游超时 | IPC、缓存命中率、频率、带宽 |
| 失败时的典型症状 | 线程都在睡，内存被栈吃光，调度延迟飙升 | 切换频繁、锁竞争、带宽打满、频率掉到基频 |

这张表最实用的推论是：**I/O 密集程序的线程数不该等于核数，CPU 密集程序的线程数不该大于核数**。搞反了就会得到两种经典故障——“20 核机器上 200 个线程都在等数据库，p99 是 3 秒”和“200 个线程算矩阵，比 20 个还慢”。

## 六、并发反而更慢的五种情形

1. **任务太小**。创建并销毁一个线程要 40–80 µs（见[成本模型](./cost-model)），去干 1 µs 的活，光建线程就亏 40–80 倍。
2. **共享写**。所有线程往同一个缓存行或同一把锁上写，硬件要把这行缓存在核之间来回搬，每次 30–80 ns，吞吐还不如单线程。
3. **工作集超过 L3**。并行访存把内存带宽打满，加核不再加吞吐——此时瓶颈已经不是 CPU。
4. **依赖链**。任务之间是严格的 A→B→C，线程只是排队等待，除了增加调度开销什么也没做。
5. **线程数远超核数**。切换成本、缓存冷启动、TLB 失效叠加，20 核上 200 个线程的有效算力可能只有 12 核的水平。

## 七、延迟、吞吐与尾延迟不是一回事

- **吞吐（throughput）**：单位时间完成的任务数。并行、批处理、流水线提升吞吐。
- **延迟（latency）**：单个任务从开始到结束的时间。减少排队、缩短临界区提升延迟。
- **尾延迟（p99/p999）**：最慢那 1% 的请求有多慢。它由调度、内存分配、锁竞争、NUMA 抖动决定。

并发**经常提升吞吐的同时恶化延迟**：请求在队列里多排了一会儿。所以“加了线程之后快了”这句话必须补上主语——是总吞吐快了，还是单个请求快了？一个 200 线程的服务完全可能 p50 从 5 ms 降到 3 ms、p999 从 40 ms 涨到 900 ms。平均值会把这两种情况混成一个“还不错”。

## 八、怎么验证你的判断

1. 先写串行版本，量出 CPU 时间与墙钟时间，算出利用率。
2. 用 1、2、4、8、20 个线程各跑一遍，把加速比画成曲线，和 Amdahl 的上限比。偏离多大，就说明有多少 $s$ 没被算进去。
3. 绑核再测一次。P/E 混跑会让 8 线程的曲线上下抖 10–20%，不绑核的数字不能用来做决策（方法见[绑核与调度](/07-affinity/)）。
4. 报告分位数，不只平均值；报告编译器版本、电源计划、是否插电。
5. 换一台机器重复一次。如果你的结论只在开发机上成立，那它还不是结论。

```powershell
# 墙钟 vs CPU 时间：后者明显小于前者，说明程序大部分时间在等
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$p  = Start-Process .\lvt.exe -NoNewWindow -PassThru -Wait
$sw.Stop()
"wall = {0:N2} s, cpu = {1:N2} s" -f $sw.Elapsed.TotalSeconds, $p.TotalProcessorTime.TotalSeconds
```

## 九、小结

- 并发是**结构**，并行是**执行**；前者决定能不能重叠，后者决定同一时刻真正在跑几条指令流。
- 等待型任务靠并发就能接近线性收益；计算型任务的收益上限是物理核数，不是逻辑核数，也不是线程数。
- Amdahl 是上限而非预测，只在“规模固定、串行比例不变”时成立；真实系统里 $s$ 会随线程数变大，所以曲线比公式更早变平。
- 同一份“8 线程”的代码，CPU 密集拿到 6.5–7.3 倍、I/O 密集拿到 7.5–7.9 倍；差异全部来自任务形态。
- 并发提升吞吐不等于改善延迟，尾延迟往往最先恶化。下一步：[进程、线程、纤程与协程](./processes-threads-fibers)讲清这些执行流到底差在哪。
