---
title: 首次触碰：页落在谁的手里
description: 物理页在第一次写时才分配，落点由当时运行的线程决定；用可运行示例验证工作集变化与访存延迟，并给出并行初始化与内存池预热的修法。
---

# 首次触碰：页落在谁的手里

<span class="chapter-meta">06 / NUMA · 约 18 分钟</span>

## 开篇结论

`malloc(1GB)` 只做了两件事：在地址空间里划一段虚拟范围，返回一个指针。**一个物理页都没分配**。真正分配发生在第一次写这一页的时候——内核在这一刻才去某个 NUMA 节点的空闲链表里取一个页框，填进页表。

于是有了本章最重要的因果链：

> **谁先写这一页，这一页就归谁所在的那个节点。**

这条规则叫首次触碰（first-touch）。它默认是对的——按需分配、不浪费内存——但它默认的是“**触摸者**”，而大多数程序里触摸者不是使用者：

- 主线程 `memset` 一块 8 GB 的缓存，然后 64 个工作线程去读它。所有页都在主线程的节点上，64 个线程里有一半在远程访存。
- 单线程加载一个大索引文件到 `std::vector`，然后交给线程池查询。索引在节点 0，线程池跑在两个节点上。
- 启动时反序列化快照，落点全在启动线程的节点，之后所有请求都跨节点。

这些 bug 的共同特征是：**代码完全正确，只是慢**。而且在本机（单节点）永远测不出来。

## 一、机制：从 `malloc` 到物理页

```mermaid
sequenceDiagram
    participant T as 工作线程（节点 1 上）
    participant K as 内核
    participant N0 as 节点 0 空闲链表
    participant N1 as 节点 1 空闲链表

    T->>K: malloc(1 GiB)
    K-->>T: 只返回虚拟地址，页表为空
    Note over T: 第一次写 offset 0
    T->>K: 缺页异常（写，匿名页）
    K->>K: 查当前 mempolicy → 默认：本地节点
    K->>N1: 取一个页框（4 KiB）
    N1-->>K: 页框
    K->>K: 建立页表项，标记可写
    K-->>T: 恢复执行，写入成功
    Note over N0: 节点 0 完全没有参与
```

四个要点：

1. **分配单位是页**（4 KiB，或 THP 的 2 MiB），不是对象。`new` 一个 64 字节的对象，实际拿走一整页。
2. **缺页是写触发的**。只读访问（读未分配的匿名页）会映射到全局共享的零页，**不分配物理内存**；一旦写，才复制出一份私有页（写时复制，COW）。
3. **落点由缺页那一刻的 mempolicy 决定**。默认策略 `MPOL_DEFAULT` 的行为是“在触发缺页的 CPU 的本地节点上分配”。所以在哪个节点跑，就在哪个节点分配。
4. **落点一旦确定，就不会自己变**。除非显式迁移（`move_pages`）、或内核的 NUMA balancing 判定它“放错了”（见 [调度与自动平衡](./scheduling)）。

```text
虚拟地址空间                     物理内存
0x7f0000_0000 ┌────────┐
              │ 未触碰 │  → 无页表项，无物理页
0x7f0000_1000 ├────────┤
              │ 已写   │  → 节点 0 的页框
0x7f0000_2000 ├────────┤
              │ 已写   │  → 节点 1 的页框（被节点 1 的线程写过）
0x7f0000_3000 ├────────┤
              │ 只读过 │  → 指向零页，共享，零成本
              └────────┘
```

同一块 `malloc` 出来的内存，物理上可以**碎在多个节点上**。这不是异常，是正常状态——一般也是你想要的状态，只要每个节点上的页都由该节点的线程使用。

## 二、反例：单线程初始化，多线程使用

这是最常见的写法，逻辑上无懈可击（片段：`kSize`、`nthreads`、`process` 由外部定义）：

```cpp
// 反例：所有页都落在 main 所在的节点
std::vector<std::byte> cache(kSize);
std::memset(cache.data(), 0, cache.size());   // 主线程 first touch

std::vector<std::jthread> workers;
for (unsigned i = 0; i < nthreads; ++i) {
  workers.emplace_back([&cache, i, nthreads] {
    // 每个线程只读写自己那一段，但页早就落在主线程的节点上了
    auto* begin = cache.data() + i * (kSize / nthreads);
    process(begin, kSize / nthreads);
  });
}
```

在两节点机器上、线程平均分布在两个节点时，实际发生的事：

| 线程组 | 访问的页在哪 | 访问类型 | 后果 |
| --- | --- | --- | --- |
| 节点 0 上的线程 | 节点 0 | 本地 | 正常 |
| 节点 1 上的线程 | 节点 0 | **远程** | 延迟 ×1.4–2.2，且占用 UPI/IF 带宽 |
| 全部线程 | — | — | 节点 0 的 IMC 承担 100% 流量，节点 1 的 IMC 空闲 |

注意最后一行：**不只是慢，还是不对称的**。一半的内存控制器在空转，另一半在排队。这时候加线程只会更糟。

修法有两个，按侵入性从小到大：

**修法 A：谁用谁初始化。** 把 `memset` 挪进工作线程，每个线程初始化自己那段。改动最小，效果最好。

**修法 B：绑定分配。** 用 `VirtualAllocExNuma` 或 `numa_alloc_onnode` 显式指定节点，见 [分配策略](./allocation)。适合“内存在 A 处创建、在 B 处使用”的结构。

## 三、完整可运行示例（Windows）

下面这段在**本机可以直接编译运行**。它做三件事：

1. 枚举 NUMA 节点（本机只有 1 个）。
2. 用 `VirtualAllocExNuma` 在该节点上要 32 MiB，打印分配前后的**工作集**——证明 `MEM_COMMIT` 之后物理页还没进来。
3. 在该节点的 CPU 上做 first touch，然后在该节点上跑随机指针追逐，测每次访存的延迟。

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
// GetProcessMemoryInfo
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t kBytes = 32ull << 20;  // 32 MiB
constexpr std::size_t kElems = kBytes / sizeof(std::uint64_t);

struct Node {
  ULONG id;
  GROUP_AFFINITY mask;
};

std::vector<Node> enumerate_nodes() {
  std::vector<Node> nodes;
  ULONG highest = 0;
  if (!GetNumaHighestNodeNumber(&highest)) return nodes;
  for (ULONG n = 0; n <= highest; ++n) {
    GROUP_AFFINITY mask{};
    if (!GetNumaNodeProcessorMaskEx(static_cast<USHORT>(n), &mask)) continue;
    nodes.push_back({n, mask});
  }
  return nodes;
}

void pin_here(const GROUP_AFFINITY& mask) {
  GROUP_AFFINITY wanted = mask;
  SetThreadGroupAffinity(GetCurrentThread(), &wanted, nullptr);
}

std::size_t working_set() {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  if (!GetProcessMemoryInfo(GetCurrentProcess(),
                            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                            sizeof(pmc)))
    return 0;
  return pmc.WorkingSetSize;
}

// 随机指针追逐：每次访问落在随机缓存行，测的是纯访存延迟
double chase_ns(const std::uint64_t* base, std::uint64_t start, std::size_t steps) {
  const auto t0 = std::chrono::steady_clock::now();
  std::uint64_t p = start;
  for (std::size_t i = 0; i < steps; ++i) p = base[p];
  const auto t1 = std::chrono::steady_clock::now();
  volatile std::uint64_t sink = p;  // 防止整段被优化掉
  (void)sink;
  return std::chrono::duration<double, std::nano>(t1 - t0).count() /
         static_cast<double>(steps);
}

}  // namespace

int main() {
  const auto nodes = enumerate_nodes();
  std::printf("nodes = %zu\n", nodes.size());
  if (nodes.empty()) return 1;

  for (const Node& node : nodes) {
    auto* buf = static_cast<std::uint64_t*>(
        VirtualAllocExNuma(GetCurrentProcess(), nullptr, kBytes,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, node.id));
    if (buf == nullptr) {
      std::printf("node %lu: VirtualAllocExNuma failed (%lu)\n", node.id,
                  GetLastError());
      continue;
    }

    const std::size_t before = working_set();

    // 第一次触碰：在 node 的 CPU 上 memset，页就分配在 node
    std::thread toucher([&] {
      pin_here(node.mask);
      std::memset(buf, 0, kBytes);
    });
    toucher.join();

    const std::size_t after = working_set();

    // 建立随机置换循环（页已落在 node 上，后续写不再改变落点）
    std::vector<std::uint32_t> perm(kElems);
    std::iota(perm.begin(), perm.end(), 0u);
    std::mt19937 rng(20261029);
    std::shuffle(perm.begin(), perm.end(), rng);
    for (std::size_t i = 0; i < kElems; ++i) buf[perm[i]] = perm[(i + 1) % kElems];

    std::thread walker([&] {
      pin_here(node.mask);
      chase_ns(buf, perm[0], kElems);  // 预热一次
      const double ns = chase_ns(buf, perm[0], kElems * 4);
      std::printf("node %lu: working set %zu -> %zu MiB, chase %.1f ns/access\n",
                  node.id, before >> 20, after >> 20, ns);
    });
    walker.join();

    VirtualFree(buf, 0, MEM_RELEASE);
  }
  return 0;
}
```

```powershell
clang++ -std=c++23 -O2 numa_first_touch.cpp -lpsapi -o numa_first_touch.exe
.\numa_first_touch.exe
```

本机连跑三次的输出：

```text
nodes = 1
node 0: working set 5 -> 37 MiB, chase 101.1 ns/access
nodes = 1
node 0: working set 5 -> 37 MiB, chase 103.4 ns/access
nodes = 1
node 0: working set 5 -> 37 MiB, chase 105.3 ns/access
```

怎么读这两个数：

- **工作集 5 → 37 MiB**：`VirtualAllocExNuma` 返回成功时，进程工作集只涨了不到 1 MiB（页表本身），32 MiB 的物理页是在 `memset` 那一刻才进来的。这就是“`MEM_COMMIT` 只记账、不搬页”的直接证据。
- **101–105 ns**：这是 32 MiB 随机指针追逐的单次延迟，**包含了随机跳转带来的 TLB miss 和 page walk**，所以比教科书上“本地 DRAM 80–120 ns”偏高。它测的是“应用真正感受到的延迟”，不是纯粹的内存控制器延迟。
- 三次都在 100 ns 上下浮动 ±4%，这是本机的量级参考。**本机只有一个节点，所以这里只有本地一行；把它和远程对比需要多节点机器。**

::: tip 为什么用随机指针追逐
顺序扫描会被硬件预取器全部命中，测出来是带宽不是延迟。随机跳跃每一跳都换一页、换一个缓存行，预取器失效，剩下的就是“一次真正的访存要走多久”。这也是 lmbench 里 `lat_mem_rd` 的思路。
:::

## 四、修法：并行初始化

把 first touch 分摊到每个会使用的线程上，是成本最低、收益最大的一步。核心只有一句：**每个线程初始化它之后要访问的那部分，并且在该线程将要运行的核上初始化**。

```cpp
// 每个节点一个线程，初始化该节点将要使用的整块内存
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

int main() {
  constexpr std::size_t kBytes = 16ull << 20;  // 16 MiB / 节点

  ULONG highest = 0;
  GetNumaHighestNodeNumber(&highest);

  std::atomic<unsigned> ready{0};  // 成功初始化的节点数（highest 只是最大编号）
  std::vector<std::jthread> workers;
  for (ULONG node = 0; node <= highest; ++node) {
    workers.emplace_back([node, &ready] {
      GROUP_AFFINITY mask{};
      if (!GetNumaNodeProcessorMaskEx(static_cast<USHORT>(node), &mask)) return;

      GROUP_AFFINITY wanted = mask;
      SetThreadGroupAffinity(GetCurrentThread(), &wanted, nullptr);  // 先落到节点上

      void* slab = VirtualAllocExNuma(GetCurrentProcess(), nullptr, kBytes,
                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE,
                                      node);  // 再按节点分配
      if (slab == nullptr) return;

      std::memset(slab, 0, kBytes);  // 最后由本节点的线程触碰
      ready.fetch_add(1, std::memory_order_relaxed);
      // 真实代码在这里把 slab 交给该节点的内存池，而不是 VirtualFree
      VirtualFree(slab, 0, MEM_RELEASE);
    });
  }
  workers.clear();  // jthread 析构时 join
  std::printf("initialized %u node(s)\n", ready.load());
  return 0;
}
```

```text
initialized 1 node(s)
```

Linux 上逻辑一模一样，只是 API 换成 `mbind` 或 `numactl --membind`，见下一节。

两个细节决定成败：

1. **线程池要在线程启动之后再初始化内存**。如果内存池在 `main` 里先建好，然后才 `emplace_back` 出一堆工作线程，所有页已经在主线程的节点上了。正确顺序是：起线程 → 每个线程在自己节点上分配并预热自己那份 → 进入主循环。
2. **交接的边界要对齐到页**。让线程 A 初始化 `[0, 1MB)`、线程 B 使用 `[512KB, 1MB)`，那 512KB 的边界处两边的落点就混在一起了。按页（4 KiB）或按大页（2 MiB）对齐切分，不要按缓存行切。

```cpp
// 片段：每个线程用 mbind 限定自己那段内存只能落在自己的节点
// 在 Linux / WSL2 下运行
#include <numa.h>
#include <numaif.h>
#include <sys/mman.h>

#include <cstring>

void init_local(void* p, std::size_t bytes, int node) {
  unsigned long nodemask = 1ul << node;
  // maxnode 是“掩码的位数”，不是节点数；写小了会 EINVAL
  if (mbind(p, bytes, MPOL_BIND, &nodemask, sizeof(nodemask) * 8, 0) != 0) {
    // 常见失败原因：maxnode 太小、cgroup cpuset 的 mems 不含该节点
    return;
  }
  std::memset(p, 0, bytes);  // 现在这些页一定落在 node 上
}
```

注意：**`mbind` 只影响尚未分配的页**。如果这块范围已经缺过页，`mbind` 会返回成功，但**一个页都不会搬**——除非带上 `MPOL_MF_MOVE`（尽力搬）或 `MPOL_MF_MOVE_ALL`（连共享页也搬，需要 `CAP_SYS_NICE`）。所以“先 `memset` 再 `mbind`”这个顺序是错的，必须先设策略再触碰。

## 五、内存池预热

对延迟敏感的服务，正确做法不是运行时修补，而是**启动时把页一次钉死**：

```text
启动阶段（每节点一个线程）
  ├─ 1. 绑定到节点 N 的 CPU
  ├─ 2. 从节点 N 预留 slab（VirtualAllocExNuma / numa_alloc_onnode）
  ├─ 3. 用非零值写满（不要用 calloc：可能拿到零页优化）
  ├─ 4. 建立自由链表
  └─ 5. 交接给该节点的工作线程
运行阶段
  └─ 只从本地 slab 取对象，永不调用全局 new
```

三个容易忽略的点：

- **用非零值写**。`calloc` 和某些 `mmap(MAP_ANONYMOUS)` 的优化会让大块零页共享同一个物理页，直到真正写入才分裂。用 `memset(p, 0xAB, n)` 确保每页都被真实触碰。
- **预热要覆盖到所有会被访问的页**，包括索引结构、哈希表的桶数组、对象池的元数据。只预热数据区、忘了元数据，运行时的分配仍然会缺页。
- **预热之后不要再 `realloc` / 扩容**。`std::vector` 扩容会 `memcpy` 到新位置，新页在**执行扩容的那个线程**的节点上，原来的局部性全部丢失。要么预留容量，要么用分块结构（每块独立分配在本地节点）。

## 六、陷阱

::: warning 五个会让落点跑偏的操作
1. **`fork()` 后的 COW**：子进程写共享页会复制一份新页，落点在**子进程当时的 CPU** 上，不是父进程的。两个进程共享同一块数据的假设在 NUMA 上不成立。
2. **`record` 与 `replay` 的线程迁移**：first touch 之后线程被调度到另一个节点，页不会跟着走。线程迁移的代价在 [07 章](/07-affinity/linux)。
3. **THP 折叠**：`khugepaged` 把 512 个 4 KiB 页折成一个 2 MiB 大页时，要求这 512 页全部已分配、可写、且在**同一个节点**上；折叠本身是“另分配一个 2 MiB 页再把内容拷过去”，所以不要求原页物理连续，但跨节点的页一定折不了，碎在多个节点的缓冲区永远拿不到大页的好处。
4. **`mmap` 文件页**：文件页的落点在 page cache 里，由**读文件的那个线程**决定，`mbind` 对文件页无效（`MPOL_BIND` 只管匿名页和私有映射的私有部分）。
5. **分配器缓存**：`free` 之后内存回到分配器的缓存，`malloc` 再拿到时**不会重新缺页**，落点还是上一次的节点。换线程复用同一块内存，局部性可能就是错的。
:::

## 七、测量与验证

判定“页落在哪”，Linux 上直接看：

```bash
# 在 Linux / WSL2 下运行
grep -E 'N[0-9]+=' /proc/$(pgrep -f ./app)/numa_maps | head -5
# 7f2c00000000 default anon=8192 dirty=8192 N0=8192
# 7f2c80000000 default anon=8192 dirty=8192 N0=4096 N1=4096
```

`N0=8192` 表示 8192 个页在节点 0，`N0=4096 N1=4096` 表示正好一半一半——后者是并行初始化生效的样子。完整的字段解释在 [测量与诊断](./measurement)。

Windows 上没有 `numa_maps`，可用的是下面两样：

```powershell
# 进程工作集：分配后应该基本不变，触碰后才涨
Get-Process -Name numa_first_touch | Select-Object WorkingSet64
```

```cpp
// 每节点可用物理内存：分配前后、触碰前后各采一次，看哪个节点掉了
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>

int main() {
  ULONG highest = 0;
  GetNumaHighestNodeNumber(&highest);
  for (ULONG node = 0; node <= highest; ++node) {
    ULONGLONG avail = 0;
    if (!GetNumaAvailableMemoryNodeEx(static_cast<USHORT>(node), &avail)) continue;
    std::printf("node %lu free: %llu MiB\n", node, avail >> 20);
  }
  return 0;
}
```

本机某次运行的输出（该值随系统负载波动，不能当稳定指标）：

```text
node 0 free: 3135 MiB
```

单节点机器上这个数字只会单调下降，看不出“落点”；多节点机器上，**哪个节点的 free 掉了，页就落在哪个节点**。这是 Windows 上最朴素也最可靠的 first-touch 证据。

## 小结

- `malloc` / `VirtualAlloc` 只给虚拟地址，**物理页在第一次写时才分配**；只读不会分配。
- 默认策略下，落点 = **触发缺页的线程所在节点**，这就是 first touch 的全部含义。
- 单线程初始化 + 多线程使用的结构，会让一半线程全程远程访存，同时一半 IMC 空转。
- 修法优先级：**并行初始化 > 显式绑定分配 > 运行时迁移**。前两个是设计问题，第三个是补救。
- `mbind` / mempolicy 只影响**尚未分配**的页；想过改现有页的落点必须用 `move_pages` 或 `MPOL_MF_MOVE`。
- 本机（单节点）能验证“页是懒分配的”，但**不能验证跨节点差异**——那需要两个节点。
