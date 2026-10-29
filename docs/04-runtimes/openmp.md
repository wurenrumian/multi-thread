---
title: OpenMP
description: 用编译指令并行化规则循环：fork-join 执行模型、schedule 策略、collapse、绑核环境变量与 task 依赖，以及它为什么不适合复杂 DAG。
---

# OpenMP

<span class="chapter-meta">04 / RUNTIMES · 约 14 分钟</span>

OpenMP 是这一章里改动成本最低的方案：不引入第三方库，不重写控制流，只在循环前加一行 `#pragma omp parallel for`。代价是它对问题的形状有强假设——**循环次数在进入循环时已知、每轮迭代互相独立、工作量大致均匀**。满足这三条，它往往是最快的；不满足，它会以最难调试的方式变慢。

结论：**规则循环用 OpenMP，不规则任务图不要硬套。** 前者是编译器帮你做循环变换，几乎没有每次迭代的调度开销；后者需要任务窃取和动态依赖，而 OpenMP 的任务模型只是“够用”，不是为通用 DAG 设计的。

## 1. fork-join 执行模型

`#pragma omp parallel` 创建一个**线程组**（team）：主线程 fork 出 N-1 个同伴，所有线程执行紧随其后的结构化块，块结束时有一个隐式栅栏（barrier），然后除主线程外全部挂起。下一次进入并行区域时，运行时通常复用这批线程，而不是重新创建——所以“第一次并行”比后续每次都要贵，做微基准时必须预热。

`#pragma omp for` 是**工作分享**（worksharing）构造：它不创建线程，只把循环迭代分配给当前 team 的成员。二者可以合并写成 `#pragma omp parallel for`，也可以分开写，以便在同一个并行区域里做多次工作分享。

```mermaid
flowchart TD
    M["主线程"] --> F["fork：创建 team（N 个线程）"]
    F --> W0["线程 0<br/>迭代块 0"]
    F --> W1["线程 1<br/>迭代块 1"]
    F --> W2["线程 N-1<br/>迭代块 N-1"]
    W0 --> B["隐式 barrier：全部到达"]
    W1 --> B
    W2 --> B
    B --> J["join：只剩主线程"]
    J --> N["下一次 parallel 复用线程"]
```

这个模型解释了两件事。第一，**并行区域内的代码是“所有线程都执行”**，只有 `for`、`sections`、`single`、`task` 这些构造才会切分工作；把普通语句写进并行区域，它会被执行 N 次。第二，**barrier 是默认行为**，循环结束前所有线程必须到齐，尾部只要有一个线程慢，整体就等它——这正是静态分块在大小核机器上翻车的原因。

## 2. 最小可运行示例

下面这个程序做三件事：串行求和作为基准；用三种 `schedule` 并行求和；打印静态分块下每个线程拿到的迭代数。它在本机（i7-13650HX，20 逻辑核，单 NUMA 节点）用 clang 22.1.3 编译并运行通过。

```cpp
#include <omp.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <vector>

namespace {

double body(std::size_t i) {
  const double x = static_cast<double>(i);
  return std::sqrt(x) + 1.0 / (x + 1.0);
}

double sum_serial(std::size_t n) {
  double s = 0.0;
  for (std::size_t i = 0; i < n; ++i) s += body(i);
  return s;
}

template <class F>
void time_ms(const char* label, F&& f) {
  const auto t0 = std::chrono::steady_clock::now();
  const double v = f();
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  std::cout << label << ms << " ms, sum = " << v << '\n';
}

}  // namespace

int main() {
  constexpr std::size_t n = 20'000'000;
  std::cout << "max threads = " << omp_get_max_threads() << '\n';

  time_ms("serial  : ", [n] { return sum_serial(n); });

  time_ms("static  : ", [n] {
    double s = 0.0;
#pragma omp parallel for reduction(+ : s) schedule(static)
    for (std::size_t i = 0; i < n; ++i) s += body(i);
    return s;
  });

  time_ms("dynamic : ", [n] {
    double s = 0.0;
#pragma omp parallel for reduction(+ : s) schedule(dynamic, 1024)
    for (std::size_t i = 0; i < n; ++i) s += body(i);
    return s;
  });

  time_ms("guided  : ", [n] {
    double s = 0.0;
#pragma omp parallel for reduction(+ : s) schedule(guided)
    for (std::size_t i = 0; i < n; ++i) s += body(i);
    return s;
  });

  const int threads = omp_get_max_threads();
  std::vector<int> chunks(static_cast<std::size_t>(threads), 0);
#pragma omp parallel
  {
    int local = 0;
    const int tid = omp_get_thread_num();
#pragma omp for schedule(static)
    for (std::size_t i = 0; i < n; ++i) ++local;
    chunks[static_cast<std::size_t>(tid)] = local;
  }
  std::cout << "static layout:";
  for (int c : chunks) std::cout << ' ' << c;
  std::cout << '\n';
  return 0;
}
```

编译与运行（MSYS2 clang64 的 bash）：

```bash
clang++ -std=c++23 -fopenmp -O2 omp04.cpp -o omp04
./omp04
```

`-fopenmp` 同时负责两件事：让编译器识别 pragma，并在链接时带上 libomp。clang64 的工具链自带 libomp；如果链接报找不到 `omp_*` 符号，先确认用的是 `/clang64/bin/clang++`，再检查有没有把 MSVC 的库路径混进来。

本机输出（单次运行，`-O2`，未绑核）：

```text
max threads = 20
serial  : 45.6 ms, sum = 5.96285e+10
static  : 9.05 ms, sum = 5.96285e+10
dynamic : 6.35 ms, sum = 5.96285e+10
guided  : 5.26 ms, sum = 5.96285e+10
static layout: 1000000 1000000 ... (共 20 个)
```

这组数字里有三个值得注意的事实。

**最好的加速比是 8.7 倍（45.6 ms → 5.26 ms，`guided`），不是 20 倍。** 20 个逻辑线程里有 12 个是 6 个 P-core 的超线程，另外 8 个是 E-core；E-core 的单核吞吐明显低于 P-core，超线程的两条流还要共享同一颗核的执行单元，而这个循环是纯算术、几乎没有访存可以和计算重叠，于是慢核直接决定整轮时长——末尾的 barrier 要等最慢的那个线程。任何“开了 N 个线程就该快 N 倍”的预期都是错的。

**静态分块完全均匀，却比动态分块慢。** `static layout` 显示每个线程正好 1,000,000 次迭代，工作量在计数上相等，但执行时间不等——因为跑在 E-core 上的线程更慢，而末尾的 barrier 要等最慢的那个。`dynamic,1024` 让快线程多拿几块，把尾部补齐。这是**异构核心机器上静态调度的典型症状**，不是 OpenMP 的 bug。

**`guided` 和 `dynamic` 在本例中接近。** `guided` 的块大小从大逐渐变小，调度次数比 `dynamic,1024` 少，适合迭代长度不可预测但总量很大的循环；本例每轮开销固定，两者差异落在噪声范围内。

重复跑几次，串行在 45–47 ms，`static` 在 7.7–9.1 ms，`dynamic`/`guided` 在 5.3–6.4 ms。看区间，不要看单次数字。

## 3. schedule 怎么选

| 子句 | 分块方式 | 调度开销 | 适合 | 不适合 |
| --- | --- | --- | --- | --- |
| `static` | 进入循环时一次性切好，默认块数约等于线程数 | 最低 | 每轮等长、同构机器、循环体很短 | 迭代长度差异大、大小核机器 |
| `static, k` | 按 `k` 个一轮轮转分配 | 极低 | 想改善局部性又不想动态 | 仍需手动猜 `k` |
| `dynamic` | 谁空闲谁取下一块，默认块大小为 1 | 每块一次原子操作 | 迭代长度不可预测 | 循环体只有几十纳秒 |
| `dynamic, k` | 同上，按 `k` 个一块 | 中 | 大多数不规则循环的默认选择 | `k` 太小导致调度占比高 |
| `guided` | 块大小指数衰减，块数随剩余量减少 | 中 | 长循环、尾部想自动收窄 | 线程间差异极大的情况 |
| `runtime` | 由 `OMP_SCHEDULE` 决定 | 取决于实际策略 | 需要不改代码做 A/B | 交付版本依赖环境变量 |

选型顺序建议：先写 `static` 看基线，再换 `dynamic, 1024` 或 `guided` 对比。不要一上来就用 `dynamic`——对短循环，每次取块的原子操作可能比循环体本身还贵。

`collapse(2)` 解决的是**嵌套循环并行度不足**的问题：外层只有几十次迭代时，光并行外层喂不饱 20 个线程，`collapse(2)` 把两层循环展平成一个迭代空间再切分。下面是片段，省略了函数上下文与数组定义：

```cpp
#pragma omp parallel for collapse(2) schedule(static)
for (int i = 0; i < 64; ++i)
  for (int j = 0; j < 4096; ++j) out[i * 4096 + j] = f(i, j);
```

前提是两层循环都是**完美嵌套**（中间没有别的语句、边界不依赖外层变量），否则程序不符合标准，编译器必须给出诊断，而不是“凑合跑”。`collapse` 也改变了内存访问顺序，展平后按行优先切分，跨线程的缓存局部性可能变差，需要实测。

## 4. 绑核：OMP_PROC_BIND 与 OMP_PLACES

OpenMP 用两个环境变量控制线程放哪：`OMP_PLACES` 定义“位置”的粒度，`OMP_PROC_BIND` 决定线程是否绑定、怎么分布。

| 变量 | 常用取值 | 含义 |
| --- | --- | --- |
| `OMP_PLACES` | `threads` | 每个硬件线程一个位置（含超线程） |
| | `cores` | 每个物理核一个位置 |
| | `sockets` | 每个插槽一个位置 |
| | `{0,1,2,3}` | 显式列出逻辑 CPU 编号 |
| `OMP_PROC_BIND` | `false` | 不绑定，交给操作系统 |
| | `true` / `master` | 绑定到主线程所在的位置集合 |
| | `close` | 尽量把线程放在相邻位置（共享缓存） |
| | `spread` | 尽量分散到不同位置（摊开带宽） |

查看运行时实际读到的配置，最省事的办法是打开诊断输出：

```bash
OMP_DISPLAY_ENV=true ./omp04
```

它会打印 `OMP_NUM_THREADS`、`OMP_PROC_BIND`、`OMP_PLACES` 的生效值，包括你没有显式设置、由运行时推断出来的默认值。排查“为什么只用了一半的核”时，这一步比读文档快。

::: warning 绑核不是越多越好
在本机做同样的 A/B：加上 `OMP_PROC_BIND=spread OMP_PLACES=cores` 后，`static` 从约 8 ms 变成约 16 ms。原因不是绑核本身有开销，而是把线程钉在不同核上之后，调度器失去了把落后线程“换到快核”的自由，在 P/E 异构机器上反而放大了不均衡。单次测量不足以下结论，但这个结果足以说明：**绑核必须 A/B，不能照抄**。绑核与 NUMA 的完整讨论在第 07 章。
:::

在容器或 Windows 处理器组环境里，可见 CPU 集合可能不是从 0 开始的连续编号，`OMP_PLACES={0,1,...}` 这种硬编码会失效甚至越界。可移植的写法是只写 `threads`/`cores` 让运行时自己枚举，或者在启动前用 `taskset`（Linux）/ 处理器组 API（Windows）限定进程可见的核。

## 5. task 与依赖

循环并行表达不了“这几个任务之间有依赖，但形状不规则”。OpenMP 3.0 起提供了 task：

```cpp
#include <omp.h>

#include <cstddef>
#include <iostream>
#include <vector>

namespace {

std::vector<double> load(std::size_t n, double scale) {
  std::vector<double> v(n);
  for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<double>(i) * scale;
  return v;
}

double merge(const std::vector<double>& a, const std::vector<double>& b) {
  double s = 0.0;
  for (std::size_t i = 0; i < a.size(); ++i) s += a[i] * b[i];
  return s;
}

}  // namespace

int main() {
  constexpr std::size_t n = 100'000;
  std::vector<double> a, b;
  double dot = 0.0;

#pragma omp parallel num_threads(4)
#pragma omp single
  {
#pragma omp task depend(out : a) shared(a)
    a = load(n, 1.0);
#pragma omp task depend(out : b) shared(b)
    b = load(n, 2.0);
#pragma omp task depend(in : a, b) shared(a, b, dot)
    dot = merge(a, b);
  }

  std::cout << "dot = " << dot << '\n';
  return 0;
}
```

`single` 保证任务只被创建一次；`depend(out : a)` 表示这个任务写 `a`，`depend(in : a, b)` 表示它读这两个变量。运行时会据此建立顺序：`merge` 在两个 `load` 都完成前不会开始，而两个 `load` 可以并行。`taskgroup` 用于等待一组任务全部结束，`taskwait` 只等当前任务的直接子任务。

这套机制能表达**扁平的、依赖写在变量上的 DAG**，但仅此而已：

| 能力 | OpenMP task | 通用 DAG 运行时（Taskflow/TBB） |
| --- | --- | --- |
| 依赖表达 | 按变量的 `in`/`out`/`inout` | 按任务节点直接连边 |
| 图能否在运行中扩展 | 只能在任务体里继续 `task` | 可以，subflow / 动态节点 |
| 负载均衡 | runtime 自主决定，不可调 | work-stealing，可调粒度 |
| 取消与异常 | 异常逃出并行区域即 `std::terminate` | 有明确的传播与取消语义 |
| 可视化 | 无 | `dump()` 导出 DOT |
| 每任务开销 | 数百纳秒到微秒 | 类似，但可批量提交 |

所以论文里那种“几千个节点、依赖关系随数据变化”的图，用 OpenMP 写出来会是几百行 `depend` 加手工维护的变量表，正确性靠人肉审查。这就是“不适合复杂 DAG”的具体含义——不是不能写，是写出来无法维护、无法验证。

## 6. 陷阱与边界

**异常不能穿过并行区域。** 在 `parallel for` 的循环体里抛出异常，标准规定会调用 `std::terminate`。需要在循环里捕获，把 `std::exception_ptr` 存进按线程索引的结果数组，循环结束后在主线程重新抛出。

**`reduction` 的私有副本不共享。** 每个线程有一份私有累加器，最后合并；这意味着你不能在循环里读 `s` 的“当前值”，也意味着归约的合并顺序不确定。浮点求和的最后几位会随线程数变化。

**伪共享常出在“每线程结果数组”上。** 写 `results[tid] += x` 时，相邻 `double` 落在同一条缓存行，20 个线程互相让缓存行失效。用 `struct alignas(64) Slot { double v; };` 或 `std::hardware_destructive_interference_size` 把槽位撑开。`reduction` 本身由运行时处理，通常没有这个问题。

**`nowait` 去掉的是 barrier，不是依赖。** 在 `for` 后加 `nowait`，后续代码可能读到还没写完的数据；只有在确实不需要等待、且你自己用别的机制同步时才用。

**嵌套并行默认关闭。** 在并行区域内再遇到 `parallel for`，默认只用一个线程执行；打开 `OMP_NESTED`/`OMP_MAX_ACTIVE_LEVELS` 之后线程数会相乘。库代码里嵌 OpenMP 尤其危险——你不知道调用者已经开了几层。

**`omp_get_max_threads()` 不等于实际线程数。** 它返回上限；受 `num_threads` 子句、`OMP_THREAD_LIMIT`、动态调整（`OMP_DYNAMIC`）影响，实际 team 大小可能更小。要打印实际值，在并行区域内调用 `omp_get_num_threads()`。

## 7. 测量清单

| 想知道 | 怎么做 |
| --- | --- |
| 实际用了几个线程 | 并行区域内打印 `omp_get_num_threads()`，或 `OMP_DISPLAY_ENV=true` |
| 每线程分到多少活 | 上面的 `static layout` 计数法，换 `dynamic` 再看分布 |
| 尾部有多长 | 记录每个线程的开始/结束时间戳，看最后一个结束比第一个晚多少 |
| 是否被内存带宽限制 | 同一循环把计算量翻倍，若时间几乎不变则是带宽受限 |
| 调度开销占比 | 循环体换成空操作，测纯调度成本；再对比真实循环 |

尾部长度是最容易被忽略的指标。总时间由最慢的线程决定，而平均值会掩盖它：20 个线程里 19 个在 5 ms 完成、1 个用了 9 ms，平均 5.2 ms，总时间 9 ms。

## 小结

- OpenMP 是编译指令层的最小并行化：`parallel` 建 team，`for` 分迭代，末尾隐式 barrier。
- `schedule` 是最重要的旋钮：等长用 `static`，不等长用 `dynamic, k` 或 `guided`；大小核机器上静态分块会被慢核拖尾。
- `collapse` 解决嵌套循环并行度不足，但要求完美嵌套，并会改变访问顺序。
- `OMP_PROC_BIND`/`OMP_PLACES` 能绑核，但绑核在异构机器上可能更慢，必须 A/B；线程实际可见的 CPU 集合由容器/处理器组决定。
- task + `depend` 能表达扁平 DAG，但没有图扩展、可视化与取消语义；复杂依赖图换 Taskflow 或 TBB。
