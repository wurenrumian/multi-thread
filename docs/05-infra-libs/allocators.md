---
title: 内存分配器
description: glibc malloc 的 arena 与锁争用、jemalloc/tcmalloc/mimalloc/snmalloc 的差异、NUMA 感知分配，以及替换分配器前后的测量方法。
---

# 内存分配器

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 23 分钟</span>

分配器变慢时的症状非常固定：**线程一多，吞吐就掉**，而且掉得没有道理——CPU 没跑满、锁的时间占比也不高。原因通常不是“分配本身慢”，而是所有线程在抢同一把锁，或者在为同一块内存来回搬运缓存行。这一页先解释默认分配器在并发下发生了什么，再给四个主流分配器的差异表，最后讲怎么替换、怎么证明替换有效——以及为什么大多数情况下你不应该替换。

## 1. 默认分配器在并发下发生了什么

以 glibc 的 `malloc` 为例。它不是一个堆，而是**一组 arena**，每个 arena 是一块独立的堆区和一把锁：

```text
线程 A ──> tcache（每线程，无锁）──┬─ 命中：直接返回，不进 arena
                                  └─ 未命中 ──┐
线程 B ──> tcache ───────────────────────────┤
                                             ▼
                                   arena 0  [mutex]  ──> 页/sbrk/mmap
                                   arena 1  [mutex]
                                   arena 2  [mutex]
                                     ...
```

三层结构，代价依次上升：

| 层 | 粒度 | 是否需要同步 | 典型代价 |
| --- | --- | --- | --- |
| tcache | 每线程，每种大小类缓存少量块 | 不需要（线程私有） | 十几个周期 |
| arena | 每 arena 一把互斥量，64 位下默认最多 `8 × 核数` 个 | 需要抢锁 | 几十到几百纳秒，竞争时更高 |
| 系统 | `sbrk`/`mmap` | 内核锁 | 微秒级 |

关键细节：

- **arena 在线程第一次分配时绑定**。正常情况下线程之后就用这个 arena，不会跟着线程迁移自动换（glibc 在争用严重时可能把线程挪到别的 arena，但那是内部策略，你控制不了）。两个线程恰好落到同一个 arena，就一直争同一把锁，哪怕机器上还有十个空闲 arena。
- **跨线程释放要回 arena**。A 分配、B 释放，B 必须进 A 那个 arena 的锁——这就是生产者-消费者程序里“明明没共享数据却也有锁竞争”的来源。
- **arena 只增不减**。碎片化之后 RSS 不会自己降下来；`malloc_trim` 能还一部分，但它是全局操作，有停顿。
- tcache 缓存的是**很小的块**（默认每种大小类几个），大对象照样直接进 arena。

所以“换分配器”真正解决的是**锁争用和跨线程释放**，不是“让一次 `malloc` 更快”。如果你的瓶颈是每次分配都要 `mmap` 一块 1 MB 的内存，换哪个分配器都没用——该改的是别每次分配。

::: tip 先量再换
在 Linux 上，判断是不是分配器问题最快的一条命令是看 `mmap`/`brk` 的调用频率和 `strace -c -f` 里的占比；再看多线程下 `perf record` 的火焰图里 `_int_malloc`/`_int_free` 占多少。占比低于 5% 时，替换分配器的收益上限就是 5%。
:::

要自己写分配器、或者比较不同实现为什么这么设计，见 [分配器的设计维度](./allocator-design)：那一页把分配器拆成八个互相牵制的决定。

## 2. 四个主流分配器

| 维度 | jemalloc | tcmalloc | mimalloc | snmalloc |
| --- | --- | --- | --- | --- |
| 归属 | Meta/Facebook 系 | Google 系（gperftools / Abseil） | Microsoft Research | Microsoft Research |
| 核心设计 | 多 arena + 每线程缓存 + size class | 每 CPU（新）或每线程（旧）缓存 + size class | 每线程堆 + 页内自由链表分段 | 无每线程缓存的“消息传递”回收 |
| 线程缓存 | 有（tcache） | 有 | 有 | **没有**，远程释放变成消息 |
| 大小类 | 细分到 8 B 级别 | 细分 | 细分 | 细分 |
| 大对象 | 直接走 extent/huge | 走 page heap | 走大块段 | 走大块段 |
| 归还策略 | 衰减式 purge，可后台线程 | 有后台释放 | 惰性/急切可配 | 惰性 |
| NUMA | `percpu_arena` 可把 arena 绑到 CPU | per-CPU 模式天然跟随当前 CPU | 按节点分配段（见官方文档） | 有限 |
| Windows | 可用，但生态偏 Linux | 可用 | **一等公民**，覆盖方式最简单 | 可用 |
| 许可证 | BSD-2-Clause | Apache-2.0（gperftools 版为 BSD-3-Clause） | MIT | MIT |
| 适合 | 长期运行、内存敏感的 Linux 服务 | Google 生态、需要成熟工具链 | 桌面/Windows、要求部署简单 | 超高核数、追求可扩展性 |

几句必要的补充：

- **jemalloc** 的默认 arena 数是 `4 × 核数`（可用 `opt.narenas` 调），purge 是衰减式的：一段时间不用才把脏页还给系统。这对“RSS 只要不涨就行”的服务很友好，对“内存必须立刻还回去”的容器不友好。
- **tcmalloc** 在公开版本里有两种模式：传统的每线程缓存，和较新的按 CPU 缓存。后者的思路是“缓存跟着 CPU 走而不是跟着线程走”，线程迁移不会丢缓存。默认是哪种随版本变化，用 `MallocExtension` 查，不要看博客。
- **mimalloc** 的卖点是**简单**：一个静态库、一个 `#include` 就能覆盖 `malloc`/`free`/`operator new`，还提供 secure 模式（自由链表加密）用来防 UAF 利用。它是四个里唯一在 Windows 上体验和 Linux 一样顺的。
- **snmalloc** 把“远程释放”变成发消息给所有者线程，因此不需要每线程缓存，线程数涨到几百时也不会因为缓存而膨胀。代价是回收有延迟，峰值内存更高。

## 3. NUMA 感知分配

分配器只能决定“从哪个节点拿页”，**不能决定页什么时候被碰到**。真正的落点由 first-touch 决定：哪个线程第一次写这页，页就落在那个线程所在的节点（细节见 [06 章 first-touch](/06-numa/first-touch)，各种绑定 API 见 [分配策略与 API](/06-numa/allocation)）。

分配器能做的有三件事：

1. **显式指定节点**。Linux 的 libnuma 提供 `numa_alloc_onnode(size, node)` / `numa_free`，以及 `numa_alloc_interleaved`（把页轮流铺到所有节点，适合只读的大表）。
2. **让 arena 跟着 CPU**。jemalloc 的 `percpu_arena` 把 arena 与 CPU 绑定：线程在哪个 CPU 上跑，就从对应的 arena 拿内存，于是页落在本地节点。这是“不改代码就让分配变 NUMA 友好”的唯一办法，但只在 Linux 上实现（构建时是否默认开启取决于配置，用时查 `MALLOC_CONF` 与 jemalloc 的 man page）。
3. **让缓存跟着 CPU**。tcmalloc 的 per-CPU 模式、mimalloc 的按节点分段，都隐含“按当前 CPU 找本地内存”的行为。mimalloc 官方 README 把 NUMA 列为特性，但具体在哪个版本、用什么选项生效，以官方文档为准。

```cpp
// Linux only，需要 libnuma（-lnuma）。Windows 上没有等价调用，
// 对应能力是 VirtualAllocExNuma，见 06 章。
#include <numa.h>
#include <cstdio>

int main() {
  if (numa_available() < 0) {
    std::printf("NUMA not available\n");
    return 0;
  }
  const int node = 0;
  void* p = numa_alloc_onnode(1 << 20, node);  // 1 MiB，落在 node 0
  if (p == nullptr) {
    return 1;
  }
  std::printf("allocated on node %d\n", node);
  numa_free(p, 1 << 20);
}
```

::: warning 本机测不出来
本教程的参考机器是单 NUMA 节点（i7-13650HX）。在这台机器上，`percpu_arena`、`numa_alloc_onnode`、interleave 全部退化成“从唯一的节点拿内存”，**看不出任何差别**。要验证这些行为，需要双路服务器，或者至少一台能开多节点的虚拟机。单节点机器上能做的实验只有：分配器之间的吞吐差异、跨线程释放的代价、purge 策略对 RSS 的影响。
:::

## 4. 怎么替换，以及为什么别急着替换

### Linux

```bash
# 方式一：链接时替换（推荐，作用域清晰）
clang++ -std=c++23 -O2 app.cpp -ljemalloc -o app

# 方式二：运行时预加载（不用重编，但会影响所有依赖；路径以发行版为准）
LD_PRELOAD=/usr/lib/x86_64-linux-gnu/libjemalloc.so.2 ./app

# 验证真的换掉了
ldd ./app | grep -E 'jemalloc|tcmalloc|mimalloc'
MALLOC_CONF=stats_print:true ./app 2>&1 | head -40
```

`LD_PRELOAD` 的坑在于“所有模块都换”——包括那些你以为不分配的第三方库，以及已经在用自己内存池的库。它适合做实验，不适合当交付方案。

### Windows / MSYS2 clang64

这里必须说清楚一件事：**Windows 上不存在真正的“全局替换”**。MinGW 编译出的每个 `.dll` 都在自己的导入表里写着 `malloc`/`free` 来自 C 运行时 DLL（clang64 目标的导入表是 `api-ms-win-crt-*` 这组转发 DLL，最终由 `ucrtbase.dll` 提供），你在 `.exe` 里定义一个同名符号，**不会**改变 DLL 内部的调用。所以：

- 用 mimalloc 时，把 `mimalloc-override` 静态库链进**每个模块**，或者在需要覆盖的翻译单元里 `#include <mimalloc-override.h>`（它会同时接管 `malloc`/`free` 和 `operator new`/`delete`）。
- 不要以为换了 exe 的分配器就换掉了整个进程；跨模块 `new`/`delete` 本来就不该发生，替换之后更容易暴露。
- 用 `mi_stats_print(nullptr)` 确认调用真的走到了 mimalloc，而不是“看起来链接上了”。

### 为什么多数项目不该换

替换分配器是一次**全局行为变更**，它同时改变了：内存占用曲线、碎片形态、调试工具（ASan/Valgrind 的替代分配器要求）、崩溃时的堆栈样子、还有你夜里排查 OOM 的思路。收益通常只有个位数百分比，风险却是整个进程。合理的顺序是：

1. 先把“热路径上的分配”去掉（对象池、`reserve`、复用缓冲）；
2. 再考虑“每线程一个分配器实例”（很多库支持自定义 arena）；
3. 最后才是全局替换，并且要有前后对比数据。

## 5. 测量

一个能直接跑的骨架。它测的不是“分配器的绝对速度”，而是**在你的线程数下，分配/释放的每次成本**——这个数字随线程数变化的曲线，才是决定要不要换的依据。

```cpp
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

int main() {
  constexpr int kThreads = 8;
  constexpr int kOpsPerThread = 200'000;
  // 混合大小：多数小对象，少量中等对象——接近真实服务的分布。
  constexpr std::size_t kSizes[] = {16, 32, 64, 128, 512};

  std::atomic<std::uint64_t> sink{0};
  // 让指针“逃逸”到编译器看不见的地方：否则 -O2 会把 malloc/free 整对删掉，
  // 你会量到 1 ns/op 这种物理上不可能的数字。
  std::atomic<void*> escape{nullptr};

  const auto t0 = std::chrono::steady_clock::now();
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&sink, &escape, t] {
        std::uint64_t local = 0;
        for (int i = 0; i < kOpsPerThread; ++i) {
          const std::size_t size = kSizes[(i + t) % 5];
          void* p = std::malloc(size);
          escape.store(p, std::memory_order_relaxed);
          // 写入首字节：触发真实的页触碰，也让这次分配有可观测的副作用。
          *static_cast<unsigned char*>(p) = static_cast<unsigned char>(i);
          local += size;
          std::free(p);
        }
        sink.fetch_add(local, std::memory_order_relaxed);
      });
    }
  }  // jthread 析构即 join
  const auto t1 = std::chrono::steady_clock::now();

  const double ns =
      std::chrono::duration<double, std::nano>(t1 - t0).count();
  const double ops = static_cast<double>(kThreads) * kOpsPerThread;
  std::printf("threads=%d  total_ops=%.0f  ns/op=%.1f  checksum=%llu\n",
              kThreads, ops, ns / ops,
              static_cast<unsigned long long>(sink.load()));
}
```

跑法：把 `kThreads` 从 1 扫到核数，每个配置跑五轮取中位数，分别用默认分配器和替换后的分配器各做一遍。

先确认基准本身没被优化掉：如果 `-O2` 下量到的是个位数纳秒甚至更小，多半是 `malloc`/`free` 被整对删除了（上面的 `escape` 就是防这个）。本机上这一项修好前后分别是 `0.7 ns/op` 和几十纳秒/次（20–60 ns 波动）——后者才是 CRT 堆的真实量级。

```powershell
clang++ -std=c++23 -O2 -pthread bench_alloc.cpp -o bench_alloc.exe
.\bench_alloc.exe
# 单线程时你会看到 ns/op 在几十纳秒量级；
# 线程数上升后曲线是否上扬，就是分配器争用的信号。
```

除了 ns/op，还要同时看下面这几项：

| 指标 | 怎么拿（Linux） | 怎么拿（Windows） | 看什么 |
| --- | --- | --- | --- |
| 分配次数与大小分布 | `heaptrack`、`perf record -g` 里的 `malloc` 栈 | ETW 堆事件、WPA 的 Heap 视图 | 谁在热路径上分配 |
| 分配器内部状态 | jemalloc `malloc_stats_print`、`mallinfo2` | mimalloc `mi_stats_print` | arena 数、缓存命中、脏页 |
| 争用 | `perf lock`（新内核）、`perf c2c` | VTune Threading 分析 | 等锁时间、跨核缓存行转移 |
| 常驻内存曲线 | `/proc/<pid>/status` 的 VmRSS | 任务管理器的“专用工作集”（近似 RSS；更准的做法是 ETW 或性能计数器） | purge 策略是否合适 |
| 尾延迟 | 自己打点 p99/p999 | 同上 | 平均延迟变好但尾延迟变坏，是典型的换分配器翻车 |

判断标准只有一条：**在真实负载下，p99 和 RSS 同时变好**。只有 ns/op 变好不算数——微基准里没有碎片，没有跨线程释放，也没有长时间运行后的 arena 膨胀。

## 6. 陷阱

- **跨模块分配/释放**。A.dll 分配、B.dll 释放，如果两个模块的分配器不是同一个，堆立刻损坏。替换分配器会把这种“本来侥幸能跑”的代码变成必崩。
- **替换后内存不归还**。jemalloc 的衰减 purge、mimalloc 的惰性归还，都会让 RSS 在峰值后停在高位。容器里按 RSS 限内存的服务要显式调 purge 参数。
- **调试工具失效**。ASan 有自己的分配器，`LD_PRELOAD` 上去会互相打架；Valgrind 会显著改变分配的时序，测出来的数不能用。
- **`malloc_usable_size` 之类的扩展**。它不是标准，不同分配器返回值不同；靠它做“省内存”的优化，换分配器就崩。
- **把分配器当成 NUMA 方案**。分配器只能选节点，不能保证页在本地被触碰。first-touch 才是决定性的。

## 7. 小结

- glibc malloc 的并发瓶颈在 arena 锁与跨线程释放，不在“分配算法本身”。
- jemalloc / tcmalloc / mimalloc / snmalloc 的核心差异是“缓存跟着谁走”：线程、CPU、还是消息。
- NUMA 感知分配只在多节点机器上有意义，且落点最终由 first-touch 决定。
- 替换分配器是全局行为变更：先去掉热路径分配，再考虑换，最后一定要用 p99 与 RSS 说话。
- Windows 上没有全局替换，覆盖范围止于你重新链接过的模块。
