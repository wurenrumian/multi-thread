---
title: 伪共享与缓存行
description: 相邻变量为什么会让两个线程互相拖慢，alignas 与 hardware_destructive_interference_size 怎么用，以及在 Windows 和 Linux 上如何验证。
---

# 伪共享与缓存行

<span class="chapter-meta">03 / MEMORY MODEL · 约 14 分钟</span>

结论先行：两个线程写**不同**变量，只要这两个变量落在同一缓存行里，硬件仍然会把它们当成同一份数据来搬运——每次写都要把整行抢到自己核上。这叫伪共享（false sharing），它不是正确性问题，TSan 不会报，而是最常见的“我的多线程代码不随核数扩展”的原因。修法只有两条：物理上分开（填充/对齐），或逻辑上合并（每线程私有 + 汇总）。

## 机制：缓存行是所有权单位

x86 的缓存行是 64 字节（部分 ARM 实现是 128 字节；Linux 上可用 `getconf LEVEL1_DCACHE_LINESIZE` 查），缓存一致性协议（MESI 一类）维护的是**行**的状态，不是字节。写一个字节之前，核心必须先把整行拿到独占（Exclusive/Modified）状态，这会让其他核里的副本失效。

```text
一个 64 字节缓存行
+----------+----------+--------------------------------------+
| counterA | counterB |            其余 48 字节               |
+----------+----------+--------------------------------------+
     ↑ 核 0 写              ↑ 核 1 写
     每次写都要把整行搬到自己核上：行在两核之间来回弹跳
```

于是两个线程并没有共享任何变量，却在共享一条缓存行。表现是：线程数从 1 增加到 2，吞吐不升反降；`perf` 里 LLC 缺失不一定高，但有大量缓存行在核间转移。缓存一致性的协议细节留给 [08 章](/08-systems/cache)，这里只需要记住一句：**写操作的成本取决于这一行现在在谁手里**。

## 最小可测实验

下面这段程序把三种布局放在一起比：两个计数器相邻、两个计数器各占一行、以及单线程交替写两个相邻计数器。三种情况做的工作量相同，唯一变量是布局和线程数。

```cpp
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

struct Packed {
    std::atomic<long> a{0};
    std::atomic<long> b{0};
};

struct alignas(64) PaddedA {
    std::atomic<long> v{0};
    char pad[64 - sizeof(std::atomic<long>)]{};
};

struct alignas(64) PaddedB {
    std::atomic<long> v{0};
    char pad[64 - sizeof(std::atomic<long>)]{};
};

template <class F>
double ns_per_op(F&& body, int ops) {
    auto t0 = std::chrono::steady_clock::now();
    body();
    auto dt = std::chrono::steady_clock::now() - t0;
    return std::chrono::duration<double, std::nano>(dt).count() / ops;
}

int main() {
    constexpr int kIters = 20000000;

    Packed packed;
    double t_packed = ns_per_op([&] {
        std::thread t1([&] { for (int i = 0; i < kIters; ++i) packed.a.fetch_add(1, std::memory_order_relaxed); });
        std::thread t2([&] { for (int i = 0; i < kIters; ++i) packed.b.fetch_add(1, std::memory_order_relaxed); });
        t1.join(); t2.join();
    }, 2 * kIters);

    PaddedA pa;
    PaddedB pb;
    double t_padded = ns_per_op([&] {
        std::thread t1([&] { for (int i = 0; i < kIters; ++i) pa.v.fetch_add(1, std::memory_order_relaxed); });
        std::thread t2([&] { for (int i = 0; i < kIters; ++i) pb.v.fetch_add(1, std::memory_order_relaxed); });
        t1.join(); t2.join();
    }, 2 * kIters);

    Packed single;
    double t_single = ns_per_op([&] {
        for (int i = 0; i < kIters; ++i) {
            single.a.fetch_add(1, std::memory_order_relaxed);
            single.b.fetch_add(1, std::memory_order_relaxed);
        }
    }, 2 * kIters);

    std::printf("packed 2t = %.1f ns/op\n", t_packed);
    std::printf("padded 2t = %.1f ns/op\n", t_padded);
    std::printf("single 1t = %.1f ns/op\n", t_single);
}
```

在本机实测（i7-13650HX，clang 22.1.3，`-O2`，未绑核，20M 次/线程，连续跑两遍）：

```text
packed 2t = 8.5 ns/op
padded 2t = 2.0 ns/op
single 1t = 3.8 ns/op
```

三个数要一起读，缺一个就会读错：

- **相邻 8.5 ns/op vs 对齐 2.0 ns/op**：同样两次 `lock inc`，布局不同差了四倍多。差值就是缓存行在核间往返的时间。
- **对齐后 2.0 ns/op 比单线程 3.8 ns/op 还快**：这不是假象，单线程里两次 `lock inc` 是同一条流水线上的串行依赖，而两个核可以各自流水。这提醒你“单线程视角”的测量会严重低估无争用时的吞吐。
- **绝对数值依赖频率、绑核、SMT**。引用时带上条件，别把它当成“fetch_add 只要 2 ns”的通用结论。

::: tip 绑核能让数字更稳
上例没有绑核，线程可能被迁到同一物理核的两个超线程上，此时“无争用”的假设就不成立。Windows 用 `SetThreadAffinityMask`，Linux 用 `sched_setaffinity`，具体写法见 [07 章](/07-affinity/)。
:::

## hardware_destructive_interference_size 的可移植性

C++17 给了两个常量：`std::hardware_destructive_interference_size`（建议的“别放在同一行”距离）与 `std::hardware_constructive_interference_size`（建议的“放在同一行”距离）。本机 libc++ 22 实测两者都是 64。

用之前要知道三件事：

1. **不是所有标准库都定义**。用特性宏判断，并提供回退值。
2. **它不是 ABI 稳定的**。GCC 13 起对它的使用有专门告警（`-Winterference-size`），因为不同 `-mtune` 下取值不同，把它写进结构体布局会让不同编译单元的 ABI 不一致。
3. **它只是建议值**。硬件的实际行大小可能是 128 字节，Intel 的相邻行预取器也会一次拉两行。

```cpp
#include <cstddef>
#include <new>   // hardware_*_interference_size 定义在 <new> 里，不是 <cstddef>

namespace tuned {
#ifdef __cpp_lib_hardware_interference_size
inline constexpr std::size_t kLine = std::hardware_destructive_interference_size;
#else
inline constexpr std::size_t kLine = 64;   // 保守回退：x86 与多数 ARM 的实际行大小
#endif

struct alignas(kLine) Counter {
    long value = 0;
    char pad[kLine - sizeof(long)]{};
};
static_assert(sizeof(Counter) == kLine);
}  // namespace tuned
```

如果这段结构体会出现在跨编译器版本的 ABI 边界（动态库导出、共享内存布局、序列化格式），**不要**用它，直接写死 `alignas(64)` 并在注释里说明理由；可移植性在这里要让位于 ABI 稳定。

## 伪共享的几种常见形态

| 形态 | 例子 | 修法 |
| --- | --- | --- |
| 相邻的独立计数器 | `std::atomic<long> counts[8]`，每线程一个 | 每个元素 `alignas(64)`，或每线程结构体填充 |
| 读-写伪共享 | 线程 A 读 `config.version`，线程 B 频繁改 `config.enabled`，两者同一行 | 把只读字段与热写字段分到不同行 |
| 队列的头尾指针 | `head` 与 `tail` 相邻，生产者写 tail、消费者写 head | 两者各占一行（SPSC 队列的标准做法） |
| 原子变量与普通数据同居 | `struct { std::atomic<bool> ready; int payload; }` | 拆开，或确认它们本来就该一起被访问 |
| 分配器相邻对象 | 两个线程各 new 一个小对象，恰好落在同一行 | 用线程本地分配器，或让对象自带填充 |

读-写伪共享值得单独强调：它不需要两个写者。只要有一个核在写，其他核里这一行的副本就会失效，读的一方每次都要重新取行。

## 每线程计数器：从布局修到算法

填充只能解决“变量碰巧相邻”，更好的做法是让写入从一开始就不共享：每个线程只写自己那一格，最后汇总一次。

```cpp
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <thread>
#include <vector>

struct alignas(64) PaddedCounter {
    std::atomic<long> value{0};
    char pad[64 - sizeof(std::atomic<long>)]{};
};

std::vector<PaddedCounter> g_counters(8);

void account(int slot, int iters) {
    for (int i = 0; i < iters; ++i) {
        // 只写自己那一格：既没有伪共享，也没有对同一变量的争用。
        g_counters[static_cast<std::size_t>(slot)].value.fetch_add(
            1, std::memory_order_relaxed);
    }
}

long total() {
    long sum = 0;
    for (auto& c : g_counters) sum += c.value.load(std::memory_order_relaxed);
    return sum;
}

int main() {
    std::vector<std::thread> pool;
    for (int i = 0; i < 8; ++i) pool.emplace_back(account, i, 1000000);
    for (auto& t : pool) t.join();
    std::printf("total=%ld\n", total());
}
```

三点要注意：

- `alignas(64)` 的结构体放进 `std::vector` 时，元素之间正好隔 64 字节，不会跨行。这依赖 C++17 的对齐 `new`（`std::allocator` 对过对齐类型会调用带对齐的 `operator new`）；更老的实现上，稳妥做法是自己按 64 字节对齐分配，或用静态数组。
- 汇总读不需要与写入同步：`main` 在 `join` 之后读，`join` 本身就建立 happens-before。所以 `total()` 里用 `relaxed` 读是安全的。
- `slot` 必须是线程私有且稳定的。线程池里常见做法是 `thread_local` 分配序号，而不是用 `std::hash<std::thread::id>` 之类的映射——后者又要一把锁。

## 验证：Linux 用 perf c2c，Windows 用采样器

**Linux（含 WSL2）** 有一把专用工具：

```bash
# 需要 root 或 perf_event_paranoid 足够低；-g 采集调用栈便于定位源码行
perf c2c record -g -- ./fs_bench --mode packed
perf c2c report -g --stats

# 关注这几列：
#   HITM         命中一条"被其他核修改过"的行 —— 伪共享的典型信号
#   Rmt HITM     跨 NUMA 节点的 HITM，比本地更贵
#   Shared Cache Line Distribution  同一行被哪些线程、哪些指令访问
```

`perf c2c` 只在 Linux 上有；它也要求程序跑得足够久，否则采样不到足够的事件。

**Windows** 没有 `perf c2c`。可用的路径有两条：一是 ETW 采样后用 WPA 打开，看 “Memory / Cache” 相关视图与跨核的缓存行转移；二是 VTune 的 Memory Access 分析，它会直接标出 “False Sharing” 候选。另外可以用一个轻量的自证方法：把 `alignas(64)` 拿掉/加上，各测一次，看吞吐是否随线程数变化——这比任何单点指标都直接。

行大小可以从系统查，避免把 64 当成永远正确：

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstddef>
#include <cstdio>
#include <vector>

int main() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
    if (len == 0) return 1;

    std::vector<std::byte> buf(len);
    auto* base = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data());
    if (!GetLogicalProcessorInformationEx(RelationCache, base, &len)) return 1;

    for (DWORD off = 0; off < len;) {
        auto* p = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (p->Relationship == RelationCache && p->Cache.Level == 1) {
            std::printf("L1 line = %u bytes\n", p->Cache.LineSize);
        }
        off += p->Size;
    }
}
```

这个查询属于“确认假设”，不是“测量性能”：知道了行大小，你才有资格判断两个变量是否真的分开。

## 陷阱与代价

**先做热冷分离，再谈填充。** 一个结构体里既有每线程频繁写的 `atomic<long> counter`，又有只读的 `config`、`name`，把它们放在一起等于让读的人也去碰那行热数据。先把结构体按访问频率拆成两块（热字段各占一行、冷字段集中放），往往比给每个字段加 `alignas` 更省内存，也更容易解释。

- **对齐不是越多越好**。每个计数器占 64 字节，计数器一多内存就膨胀，遍历时还会多消耗带宽。只对**写热点**做隔离。
- **`alignas` 只影响布局，不影响访存**。它不会让编译器生成特殊指令，也不改变一致性协议。
- **对齐到 64 不保证不冲突**。Intel 的相邻行预取会把下一行也拉进来，有时需要 128 字节间隔；只有测量能告诉你。
- **不要用 `volatile` 或 `#pragma pack` 解决**。前者不影响缓存行，后者只会让布局更糟。
- **先把锁的争用排除**。一把热互斥量内部的缓存行争用是设计问题，填充解决不了。

## 小结

1. 伪共享是“不同变量共享一条缓存行导致的写所有权争抢”，不是逻辑错误，也不会被 TSan 发现。
2. 量化它只需要一个对照实验：相邻 vs 对齐，再和单线程视角比一次。
3. `alignas(64)` 是最直接的修法；`hardware_destructive_interference_size` 更好看，但要知道它的 ABI 风险与可用性差异。
4. Linux 用 `perf c2c` 的 HITM 列定位；Windows 用 ETW/VTune 或“改布局再测”的自证法。
5. 只在写热点上填充，其余地方让布局保持紧凑。

性能问题解决了，下一节换一个方向：那些不会变慢、而是直接出错的并发缺陷，以及怎么用工具把它们抓出来。见 [数据竞争、死锁与排查](./hazards)。
