---
title: 分配策略：把内存放到正确的节点
description: numactl 的 membind 与 interleave、mbind、set_mempolicy、move_pages、numa_alloc_onnode、Windows VirtualAllocExNuma 的语义与选型，以及 THP 和分配器对 NUMA 的影响。
---

# 分配策略：把内存放到正确的节点

<span class="chapter-meta">06 / NUMA · 约 18 分钟</span>

## 开篇结论

三条路可以把内存放到指定节点，代价和粒度完全不同：

| 层次 | 手段 | 粒度 | 什么时候用 |
| --- | --- | --- | --- |
| 进程级 | `numactl --membind=N` / `--interleave` | 整个进程 | 压测、临时验证、简单服务 |
| 代码级 | `mbind` / `set_mempolicy` / `numa_alloc_onnode` | 一段地址范围或一个线程 | 生产代码，需要按对象分节点 |
| 平台级 | `VirtualAllocExNuma` / TBB constraints | 一次分配 | Windows，或需要和线程池对齐 |

选择依据不是“哪个更强”，而是**内存在哪里被创建**：

- 内存在启动时一次创建、之后只读 → **interleave**（追求带宽，放弃局部性）。
- 内存由某个线程创建、也只被它使用 → **不用管**，first touch 已经对了。
- 内存由 A 创建、被 B 使用 → **显式绑定**，或者把创建搬到 B 上（见 [首次触碰](./first-touch)）。
- 内存被所有节点共享、读写都频繁 → **interleave**，否则拥有者节点会成为瓶颈。

## 一、五种 mempolicy 的语义

Linux 的 `mempolicy` 是“缺页时的分配决策函数”。它只管**尚未分配的页**，这一点是所有坑的源头。

| 策略 | 含义 | 内存用尽时 | 典型用途 |
| --- | --- | --- | --- |
| `MPOL_DEFAULT` | 在触发缺页的 CPU 的本地节点分配 | 回退到其他节点 | 默认，多数情况够用 |
| `MPOL_BIND` | 只允许在给定节点集合内分配 | **直接在本地集合内回收/失败**，不回退 | 严格局部性，实时系统 |
| `MPOL_PREFERRED` | 优先给定节点，满了才用别的 | 回退到任意节点 | 希望局部但能容忍溢出 |
| `MPOL_PREFERRED_MANY` | 给定一组优先节点（5.15+） | 回退 | 多节点容错 |
| `MPOL_INTERLEAVE` | 按页轮转分配到各节点 | 均匀分布 | 大数组、只读共享数据、带宽优先 |

命令与 API 的对应关系：

| 目的 | numactl | 系统调用 / libnuma |
| --- | --- | --- |
| 只用节点 0 的内存 | `--membind=0` | `mbind(p, n, MPOL_BIND, mask, ...)` 或 `set_mempolicy` |
| 优先节点 0 | `--preferred=0` | `MPOL_PREFERRED` |
| 所有节点轮转 | `--interleave=all` | `MPOL_INTERLEAVE` |
| 只在节点 0 的 CPU 上跑 | `--cpunodebind=0` | `sched_setaffinity`（见 [07 章](/07-affinity/linux)） |
| 内存 + CPU 都绑到节点 0 | `--cpunodebind=0 --membind=0` | 两者组合 |

::: warning `--cpunodebind` 不绑内存，`--membind` 不绑 CPU
这是最高频的误用。`numactl --cpunodebind=0 ./app` 只是把线程限制在节点 0 的 CPU 上，**内存仍然按 first touch 分配**——因为线程只在节点 0 跑，缺页也发生在节点 0，最终结果碰巧是对的。但只要进程里有任何线程或线程池跨节点，这两者就必须分开配置。正确的“全绑”是两条都写。
:::

## 二、`numactl`：进程级，最快见效

```bash
# 在 Linux / WSL2 下运行
numactl --hardware                                  # 先确认有几个节点
numactl --membind=0 -- ./server                     # 所有内存只从节点 0 分配
numactl --interleave=all -- ./stream_bench          # 按页轮转
numactl --cpunodebind=0 --membind=0 -- ./server     # CPU 和内存都限定在节点 0
numactl --show                                      # 确认生效（看进程内部）
```

`numactl` 的价值在于**零改动验证**：先不改代码，用它跑一遍，看性能有没有变化。如果 `--membind=0` 明显更快，说明你的程序确实有跨节点问题；如果毫无变化，要么本来就没问题，要么瓶颈不在内存。

它的局限同样明显：策略作用于整个进程，且**被 `exec` 后的所有子进程继承**。一个进程里有两个需要不同节点的子系统时，`numactl` 就无能为力了。

## 三、代码级：`mbind` 与 `set_mempolicy`

`mbind` 作用于**一段地址范围**，`set_mempolicy` 作用于**当前线程**（并被子线程继承）。这两个才是生产代码里的工具。

```cpp
// 在 Linux / WSL2 下运行，需要 libnuma-dev
#include <numa.h>
#include <numaif.h>
#include <sys/mman.h>

#include <cstddef>
#include <cstdio>
#include <cstring>

int main() {
  constexpr std::size_t kBytes = 1ull << 30;  // 1 GiB

  void* p = mmap(nullptr, kBytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 1;

  // 关键顺序：先设策略，再触碰。反过来无效。
  unsigned long nodemask = 1ul << 0;  // 只用节点 0
  if (mbind(p, kBytes, MPOL_BIND, &nodemask, sizeof(nodemask) * 8,
            MPOL_MF_STRICT) != 0) {
    std::perror("mbind");
    return 1;
  }

  std::memset(p, 0xAB, kBytes);  // 现在这 1 GiB 全部落在节点 0
  std::printf("bound %zu MiB to node 0\n", kBytes >> 20);

  munmap(p, kBytes);
  return 0;
}
```

三个必须知道的语义：

1. **`mbind` 只影响未来缺页**。对已经 `memset` 过的范围，它返回成功但不搬页——除非加 `MPOL_MF_MOVE`（尽量搬）或 `MPOL_MF_MOVE_ALL`（连共享页也搬，需要 `CAP_SYS_NICE`）。
2. **`MPOL_MF_STRICT` 让“搬不动”变成错误**。不加这个标志，`mbind` 可能静默地只处理了一部分页。生产代码建议加上，让失败可见。
3. **`set_mempolicy` 有继承性**。线程设置后，它创建的**子线程继承**，子线程再分配的内存也落在同一节点。这让它非常适合“每节点一个 worker”的结构：worker 启动第一件事就是 `set_mempolicy` 到自己的节点，之后所有 `malloc` 自动是本地的。

```cpp
// 片段：每个 worker 启动时调用一次，之后它做的所有分配都在本节点
// 在 Linux / WSL2 下运行
#include <numa.h>
#include <numaif.h>

#include <cstdio>

void bind_current_thread_to_node(int node) {
  unsigned long mask = 1ul << node;
  if (set_mempolicy(MPOL_BIND, &mask, sizeof(mask) * 8) != 0) {
    std::perror("set_mempolicy");
  }
}
```

::: danger `MPOL_BIND` 没有回退
`MPOL_BIND` 的语义是“只准在这里分配”。节点 0 满了之后，内核会在节点 0 内回收、压缩、甚至 OOM，**绝不会借用节点 1 的内存**。在节点内存不等、或单个节点装不下工作集的服务上，这会导致明明有空闲内存却 OOM。要么用 `MPOL_PREFERRED`，要么确保每节点的工作集小于该节点内存（留 20% 余量）。
:::

## 四、迁移已有页：`move_pages`

页已经分配错了，改策略没用，得搬。

```cpp
// 在 Linux / WSL2 下运行
#include <numa.h>
#include <numaif.h>

#include <cstddef>
#include <vector>

// 把 [p, p+pages*4096) 搬到 node
int migrate(void* p, std::size_t pages, int node) {
  std::vector<void*> addrs(pages);
  std::vector<int> status(pages, 0);
  for (std::size_t i = 0; i < pages; ++i) {
    addrs[i] = static_cast<char*>(p) + i * 4096;
  }
  // 返回值是“实际失败的页数”，不是 errno 风格的 -1
  const long failed = move_pages(0, pages, addrs.data(), nullptr, status.data(), 0);
  if (failed < 0) return -1;

  int moved = 0;
  for (int s : status) {
    if (s == node) ++moved;  // 成功时 status 写回目标节点号
  }
  return moved;
}
```

`move_pages` 的真实成本是**一次页复制 + TLB shootdown**：4 KiB 页要 `memcpy` 4 KiB，2 MiB 大页要复制 2 MiB。搬 1 GB 大约是几十毫秒量级，还会让目标核的 TLB 全部失效。**它是运维工具，不是热路径工具。**

传输参数：`move_pages(pid, count, pages, nodes, status, flags)`，`pid=0` 表示当前进程，`nodes` 传 `nullptr` 时只查询不搬（`status` 返回每页当前所在节点）——这个查询用法非常有用，见 [测量与诊断](./measurement)。

## 五、显式分配：`numa_alloc_onnode`

不想管策略继承、也不想管缺页顺序时，直接用“在节点 N 上分配”的 API：

```cpp
// 在 Linux / WSL2 下运行
#include <numa.h>

void* p = numa_alloc_onnode(1ull << 30, 0);  // 1 GiB，节点 0
if (p == nullptr) { /* 节点 0 内存不足 */ }
// ... 使用 ...
numa_free(p, 1ull << 30);   // 必须用 numa_free，长度要一致
```

`numa_alloc_onnode` 内部是 `mmap` + `mbind(MPOL_BIND)`：它只**设定策略**，页仍然在第一次写时到位。好处是**不依赖调用者线程的位置**——任何线程调用都得到同一个结果，这正是“内存在 A 处创建、B 处使用”场景的正解；代价是 `numa_alloc_onnode` 返回时物理内存还没占住，需要紧接着 `memset` 才算真正落地。

对应的还有 `numa_alloc_interleaved`（轮转）、`numa_alloc_local`（当前节点）、`numa_alloc`（默认）。

## 六、Windows：`VirtualAllocExNuma`

Windows 的模型简单得多：**分配时指定节点，之后不再有策略**。没有 `mbind` 的等价物，也不能改已分配内存的节点（只能复制到新分配的内存）。

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>

int main() {
  ULONG highest = 0;
  GetNumaHighestNodeNumber(&highest);

  for (ULONG node = 0; node <= highest + 1; ++node) {  // 故意多试一个不存在的节点
    GROUP_AFFINITY mask{};
    const bool known =
        GetNumaNodeProcessorMaskEx(static_cast<USHORT>(node), &mask) != FALSE;

    void* p = VirtualAllocExNuma(GetCurrentProcess(), nullptr, 64ull << 20,
                                 MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, node);
    if (p == nullptr) {
      // ERROR_INVALID_PARAMETER (87)：节点不存在
      std::printf("node %lu (has cpu=%d): alloc failed, error=%lu\n", node,
                  static_cast<int>(known), GetLastError());
      continue;
    }

    ULONGLONG avail = 0;
    GetNumaAvailableMemoryNodeEx(static_cast<USHORT>(node), &avail);
    std::printf("node %lu (has cpu=%d): alloc ok at %p, free=%llu MiB\n", node,
                static_cast<int>(known), p, avail >> 20);
    VirtualFree(p, 0, MEM_RELEASE);
  }
  return 0;
}
```

本机（单节点，i7-13650HX）的编译与真实输出：

```powershell
clang++ -std=c++23 -O2 numa_alloc.cpp -o numa_alloc.exe
.\numa_alloc.exe
```

```text
node 0 (has cpu=1): alloc ok at 000001FBEABC0000, free=2541 MiB
node 1 (has cpu=0): alloc failed, error=87
```

两行输出说明了两件事：

- **节点 1 不存在**，`VirtualAllocExNuma` 明确返回 `NULL` 加 `ERROR_INVALID_PARAMETER`，不会悄悄回退到节点 0。这让“按节点数循环分配”的代码在多节点机器上不需要额外检查。
- `free` 是该节点当前可用物理内存，随系统负载波动，同一天不同时刻能差 1 GB 以上。**不要拿它当稳定指标**，只用来判断“哪个节点掉了”。

Windows 上还有两点：

1. **`MEM_COMMIT` 不等于物理页已分配**。`VirtualAllocExNuma` 只是记账，页仍然在第一次写时到位（工作集证据见 [首次触碰](./first-touch)）。真正“立即拿物理页”只能用大页（`MEM_LARGE_PAGES`，需要 `SeLockMemoryPrivilege` 且必须一次提交完成）。
2. **没有 interleave**。Windows 不支持把一段内存按页轮转分配到多个节点。想要“带宽均匀”，只能自己按节点分配多块、在应用层轮转访问。

## 七、interleave 用在哪

`MPOL_INTERLEAVE` 经常被误用成“NUMA 优化开关”，其实它解决的问题很窄：

**适用**：

- **只读或弱共享的大数组**，被所有节点同时读。典型：推荐系统的 embedding 表、只读字典、模型权重、全局配置快照。这种情况没有“正确的节点”，只能摊平。
- **带宽受限的流式处理**，单节点 IMC 打不满，需要多个节点的内存控制器并行供数。
- **无法确定使用者的启动期数据**，比如大配置文件、快照。

**不适用**：

- **写密集的共享数据**。interleave 会让每次写都可能落到远程节点，而且缓存一致性流量跨互连，比“集中在一个节点”更慢。
- **小对象**。interleave 以页为单位，一个 64 字节的对象谈不上“轮转”，反而让相邻对象的落点随机，破坏了空间局部性。
- **延迟敏感的单线程热路径**。interleave 保证的是“平均”，代价是**一半的访问变远程**，p50 变差、p99 更差。

判断标准很简单：**这块内存是不是所有节点都在等量访问、且写很少？** 是 → interleave；否 → 别用。

## 八、THP 与 NUMA 的交互

透明大页（THP，2 MiB）和 NUMA 是耦合的，因为**一个大页只能来自一个节点**：

| 现象 | 原因 | 后果 |
| --- | --- | --- |
| 开启 THP 后跨节点比例“变粗” | 2 MiB 内的 4 KiB 页必须都在同一节点才能折叠（折叠时会另分配一个大页并复制内容） | 统计粒度从 4 KiB 变成 2 MiB，混住的边界页无法折叠 |
| first touch 的影响被放大 | 折叠发生在第一次触碰该 2 MiB 范围的线程上 | 一个线程的一次写，决定了 2 MiB（而不是 4 KiB）的落点 |
| `madvise(MADV_HUGEPAGE)` 后内存不涨 | 需要 `khugepaged` 后台折叠，或 `madvise` + 触碰 | 短生命周期进程看不到效果 |
| `mbind` 对已折叠的大页效果差 | 要么把大页拆开，要么整体迁移 | 迁移开销和失败率都更高，先 `MADV_NOHUGEPAGE` 再迁 |

实操建议：

```bash
# 在 Linux / WSL2 下运行
cat /sys/kernel/mm/transparent_hugepage/enabled     # [always] madvise never
cat /sys/kernel/mm/transparent_hugepage/defrag      # 碎片整理策略
grep AnonHugePages /proc/meminfo                    # 已折叠的总量
```

- 需要**严格按页控制落点**的场景（小对象池、精细分片），用 `MADV_NOHUGEPAGE`，把粒度退回到 4 KiB。
- 需要**大页降低 TLB 压力**的场景（数据库 buffer pool、向量检索），先按节点分配大块，再 `MADV_HUGEPAGE`，最后**用该节点的线程触碰**——顺序错了就白做。
- THP 的细节（`khugepaged`、`defrag`、`/sys/kernel/mm/transparent_hugepage`）在 [08 章](/08-systems/cache)展开，这里只记一条：**大页把 NUMA 错配影响的范围放大 512 倍**——错一次，错的是 2 MiB 而不是 4 KiB。

## 九、分配器与 NUMA

`malloc` 不感知 NUMA，它只知道“向内核要页”。所以：

| 分配器 | NUMA 支持 | 说明 |
| --- | --- | --- |
| glibc malloc | 无显式支持 | 每个线程一个 arena 减少锁竞争，但 arena 里的页来自 first touch，跨线程复用会串节点 |
| jemalloc | 有 `percpu_arena`、`oversize_threshold` 等选项 | 减少跨线程复用，但**不会自动按节点绑定**；要按节点分区得自己起多份实例或配合 `numactl` |
| tcmalloc | 部分版本提供 NUMA 感知的页面分配 | 版本差异大，以对应版本文档为准 |
| mimalloc | 有 NUMA 感知的选项 | 需要显式开启，默认行为仍是跟随 first touch |
| 自己写的池 | 完全可控 | 每节点一个池，最可靠，也最需要维护 |

一个绕不开的事实：**分配器缓存会隐藏落点**。`free` 之后内存回到分配器，`malloc` 再拿到时**不会重新缺页**，于是“这块内存现在在哪个节点”取决于历史，不取决于当前线程。这就是为什么高并发服务运行几小时后局部性会漂移——没有 bug，只是缓存里混了别的节点的页。

对策只有两个：**每节点独立的分配器实例**（推荐的工程解法），或者**定期重启/重建池**（运维解法）。

## 十、陷阱

::: warning 六个会让策略失效的操作
1. **先触碰后 `mbind`**：只影响未分配的页，已分配的页原封不动。
2. **容器里 `mbind` 返回 `EINVAL`**：cpuset 的 `mems` 不包含目标节点时，内核直接拒绝。容器要用 `--cpuset-mems` 放开节点。
3. **`numactl` 与代码内 `mbind` 冲突**：`numactl --interleave` 设的是进程策略，代码里再 `mbind` 会覆盖它，但只覆盖被 `mbind` 的那段范围。调试时很容易搞混“到底哪个生效了”。
4. **`fork` 继承策略**：父进程 `MPOL_BIND` 到节点 0，子进程也继承，即使子进程跑在节点 1 上。
5. **`MPOL_INTERLEAVE` + `MPOL_MF_STRICT`**：interleave 的目标是“所有节点”，`STRICT` 遇上节点内存不等会让部分页迁移失败。
6. **`numa_alloc_onnode` 配 `free`**：必须用 `numa_free`，长度一致；用 `free` 会破坏 libnuma 的簿记。
:::

## 十一、测量与验证

```bash
# 在 Linux / WSL2 下运行
numactl --membind=0 -- ./app &
grep -c . /proc/$!/numa_maps                # 映射段数量
awk '/N[0-9]+=/{print}' /proc/$!/numa_maps | head -3
# 7f... default anon=262144 dirty=262144 N0=262144      ← 全部在节点 0，membind 生效
# 7f... interleave:0-1 anon=262144 N0=131072 N1=131072  ← 轮转，interleave 生效
```

判定标准：

- `N0=` 独占 → 绑定成功。
- `N0=` 与 `N1=` 各占一半 → interleave，或并行初始化（两者在 `numa_maps` 里看起来一样，靠策略字段区分：`interleave:0-1` 会显式标出来）。
- 两个节点都有但比例不是 1:1 → 有页落错了，通常来自不同线程的触碰。

Windows 上只能间接验证：**分配前后各看一次 `GetNumaAvailableMemoryNodeEx`**，掉了的那个节点就是落点；或者在 VTune 的内存访问分析里看 remote/local 比例（见 [测量与诊断](./measurement)）。

本机（单节点）能验证的只有“命令跑不跑得通、策略字段对不对”：`numa_maps` 里永远只有 `N0=`，`--membind=1`、搬到节点 1 这类操作会直接失败（`EINVAL` 或 `ENODEV`）。**落点差异本身需要两个及以上节点才看得到**，不要在一台单节点机器上得出“membind 没用”的结论。

## 小结

- 五种策略里，`BIND` 最严格（无回退，可能 OOM），`INTERLEAVE` 最“平均”（无局部性），`DEFAULT` 最省事（跟随触碰者）。
- **顺序永远是：设策略 → 触碰**。反过来策略无效。
- `numactl` 适合零改动验证；`mbind` / `set_mempolicy` 适合按对象或按线程控制；`numa_alloc_onnode` / `VirtualAllocExNuma` 适合“创建者不是使用者”的结构。
- **interleave 只解决“所有节点等量访问”的场景**，写密集共享数据用它会更慢。
- THP 把 NUMA 的粒度从 4 KiB 放大到 2 MiB：一次错误的 first touch 决定的落点范围放大 512 倍（单次访存的延迟倍数不变），分配器缓存则会让落点随历史漂移。
- Windows 只有“分配时指定节点”，没有策略和 interleave——这是平台能力的真实差距，不是配置问题。
