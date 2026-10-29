---
title: TLB 与大页
description: 虚拟地址翻译的层级、TLB 命中与 page walk 的代价、2MB/1GB 大页与 THP，以及大页在内存浪费和分配延迟上的账单。
---

# TLB 与大页

<span class="chapter-meta">08 / SYSTEMS · 约 17 分钟</span>

上一页讲的是“数据在哪一层缓存”。这一页讲一个更隐蔽的层：**在数据被取回来之前，CPU 得先知道它的物理地址在哪**。

结论：地址翻译本身很快（TLB 命中几乎免费），但 TLB 只装得下几千条映射。工作集一旦按 4 KB 页散开到几 GB，每次访存都可能触发一次 page walk，代价相当于多访问一到四次内存。大页的作用就是把“几千条映射”放大 512 倍，让 TLB 重新覆盖你的工作集——它省的是翻译，不是带宽。

## 1. 一次访存要翻译几次

x86-64 在 4 KB 页下用四级页表，48 位虚拟地址被切成五段：

```text
 47          39 38          30 29          21 20          12 11          0
+--------------+--------------+--------------+--------------+--------------+
|  PML4 (9 bit)|  PDPT (9 bit)|   PD (9 bit) |   PT (9 bit) | offset (12b) |
+--------------+--------------+--------------+--------------+--------------+
       |              |              |              |              |
       v              v              v              v              v
    CR3 指向      下一级表页      下一级表页     下一级表页     页内 4096 B
```

关键点：**每一级都是一次内存访问**。CR3 里有 PML4 的物理基址，但 PDE/PTE 本身存在内存里。理想情况下一次访存要额外读 4 个表项。

大页把这棵树砍短：

| 页大小 | 地址切分 | 页表级数 | 一条 PTE 覆盖 | 典型用途 |
| --- | --- | --- | --- | --- |
| 4 KB | 9 + 9 + 9 + 9 + 12 | 4 级 | 4 KB | 默认，细粒度、可换出 |
| 2 MB | 9 + 9 + 9 + 21 | 3 级（PD 项直接指向 2 MB 页） | 2 MB | THP、Windows large pages |
| 1 GB | 9 + 9 + 30 | 2 级（PDPT 项直接指向 1 GB 页） | 1 GB | 数据库 buffer pool、DPDK |

## 2. TLB：几千条映射的缓存

TLB 就是页表的缓存，分两级：

| 层级 | 典型条目 | 覆盖 4 KB 页 | 覆盖 2 MB 页 | 说明 |
| --- | --- | --- | --- | --- |
| L1 dTLB | 64 条（4 KB）+ 32 条（2 MB） | 256 KB | 64 MB | 每核私有，命中 1 周期 |
| L2 STLB | 约 1.5K–2K 条，统一 | 约 6–8 MB | 约 3–4 GB | 每核私有，命中约 7 周期 |

数字是量级，具体型号差异很大，但两个结论稳定：

1. **4 KB 页下，TLB 只能覆盖个位数 MB。** 一个 20 GB 的哈希表做随机点查，几乎每次访存都是 TLB miss。
2. **2 MB 页下，覆盖范围放大 512 倍。** 同样 4 GB 工作集，2 MB 页只需要约 2048 条映射，勉强装进 STLB；4 KB 页需要 100 万条，绝无可能。

## 3. page walk 的真实代价

TLB miss 之后，硬件（或操作系统，看架构）要走一遍页表。代价取决于“页表项是否还在缓存里”：

- 四级都命中 L1/L2：额外十几纳秒，接近无感。
- 页表项落在 L3 或 DRAM：一次 miss 追加 50–150 ns，相当于把这次访存的成本翻倍。
- 多核同时 walk 同一片区域：页表页本身也会成为争抢点（page walk 的伪共享）。

用[缓存页](./cache)那个步长遍历程序可以间接看到它（把工作集换掉、保持步长不变，或者在它基础上改成指针追逐）。同一个程序，只改工作集大小，在 i7-13650HX 上一次运行的结果：

```text
 working set         ns/hop
       32 KiB          1.09     # L1，TLB 全覆盖
      256 KiB          3.57     # L2，TLB 全覆盖
     1024 KiB          4.61     # L3，TLB 仍覆盖（256 页）
    16384 KiB         68.24     # 超过 L3，开始走 DRAM，但 4096 页仍勉强在 STLB
   131072 KiB        112.01     # 3.2 万页，TLB 覆盖不住，page walk 叠加
```

从 16 MB 到 128 MB，工作集只大了 8 倍，每次访问却贵了 64%。里面既有“更多数据在 DRAM”，也有“TLB 开始漏”。要把两者分开，就得看计数器，而不是看时间（见第 8 节）。

## 4. 大页的几种形态

| 形态 | 平台 | 页大小 | 谁来决定 | 特点 |
| --- | --- | --- | --- | --- |
| 显式 hugetlbfs | Linux | 2 MB / 1 GB | 管理员预留 + 进程 `mmap` | 必须预先 `vm.nr_hugepages`，不会被换出 |
| THP `always` | Linux | 2 MB（`hpage_pmd_size`） | 内核自动 | 透明、无需改代码；`khugepaged` 后台合并会带来抖动 |
| THP `madvise` | Linux | 2 MB | 应用显式 `madvise` | 可控，推荐给服务 |
| THP `never` | Linux | — | 关闭 | 数据库厂商常要求这样配 |
| Large Pages | Windows | 通常 2 MB | 应用 `VirtualAlloc(MEM_LARGE_PAGES)` | 需要特权，整块锁定，不可分页 |
| 显式 1 GB 页 | Linux | 1 GB | 启动参数 + hugetlbfs | 只适合超大、长期驻留的池 |

发行版默认多半是 `always` 或 `madvise`，先查再谈优化：

```bash
cat /sys/kernel/mm/transparent_hugepage/enabled
# [always] madvise never
cat /sys/kernel/mm/transparent_hugepage/hpage_pmd_size
# 2097152
```

## 5. Linux：用 madvise 显式要大页

THP 的 `madvise` 模式给了应用一个开关。要点是：**先 `madvise`，再触碰页面**——物理页是在首次写入时分配的，顺序反了就没有大页可用。

```cpp
// Linux 专用：Windows 上没有 madvise/mmap 的这套语义，未在 Windows 编译。
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

int main() {
    constexpr std::size_t kBytes = 1ull << 30;  // 1 GiB
    void* p = mmap(nullptr, kBytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { std::perror("mmap"); return 1; }

    // 关键一步：在第一次写之前声明“这块希望用大页”。
    if (madvise(p, kBytes, MADV_HUGEPAGE) != 0) {
        std::perror("madvise");  // 内核不支持 THP 时会失败，但不致命
    }

    std::memset(p, 1, kBytes);  // 首次触碰 → 缺页 → 按 2 MB 粒度分配
    std::printf("touch done, base page size = %ld\n", sysconf(_SC_PAGESIZE));
    munmap(p, kBytes);
}
```

验证是否真的拿到了大页，看 `smaps` 里的 `AnonHugePages`：

```bash
# <pid> 是仍在运行的被测进程；程序先别退出，否则 smaps 里什么都读不到
grep -i AnonHugePages /proc/<pid>/smaps | awk '{s+=$2} END {print s " kB"}'
# 只想要汇总值可以读 smaps_rollup
grep -i AnonHugePages /proc/<pid>/smaps_rollup
# 期望：接近 1048576 kB（1 GiB）；若为 0，说明没合并成功
```

如果只看到 0，常见原因有三个：`enabled` 是 `never`；内存碎片导致分配不出连续的 2 MB；`madvise` 在 `memset` 之后才调用。

## 6. Windows：Large Pages 与 SeLockMemoryPrivilege

Windows 的大页是**特权 + 整块**模型：进程必须持有 `SeLockMemoryPrivilege`，内存一旦分配就被锁定，不能分页到磁盘，释放必须整块。

先给账户授权（一次性，需要管理员）：`secpol.msc` → 本地策略 → 用户权限分配 → **锁定内存页** → 加入你的账户或服务账户；然后确认：

```powershell
whoami /priv | Select-String Lock
# SeLockMemoryPrivilege            锁定内存页         已禁用
```

显示“已禁用”是正常的：特权在令牌里，但默认未启用，进程启动时还需要 `AdjustTokenPrivileges` 打开它。没做这一步时，`VirtualAlloc` 会失败并返回 `ERROR_PRIVILEGE_NOT_HELD (1314)`。

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstddef>
#include <cstdio>

int main() {
    // 必须先持有 SeLockMemoryPrivilege（见正文的命令），否则这里返回
    // nullptr 且 GetLastError() == ERROR_PRIVILEGE_NOT_HELD (1314)。
    const SIZE_T gran = GetLargePageMinimum();
    if (gran == 0) {
        std::printf("large pages unsupported, err=%lu\n", GetLastError());
        return 1;
    }

    const SIZE_T bytes = gran * 512;  // 512 个大页，2 MiB 页时即 1 GiB
    void* p = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (p == nullptr) {
        std::printf("VirtualAlloc failed, err=%lu (1314 = 缺权限)\n", GetLastError());
        return 2;
    }

    // 大页不可分页，用完必须整块释放；这里演示的是成功的路径。
    std::printf("large page = %zu B, reserved %zu B at %p\n",
                static_cast<std::size_t>(gran), static_cast<std::size_t>(bytes), p);
    VirtualFree(p, 0, MEM_RELEASE);
}
```

在没有被授予该特权的账户下，这段程序会直接打印 `VirtualAlloc failed, err=1314 (1314 = 缺权限)` 并退出——本机就是这样，所以要把它当成正常分支处理，而不是异常。

::: warning Windows 大页的三个硬限制
**必须整块释放**，不能部分 `VirtualFree`；**不可分页**，会永久占用物理内存，分配 8 GB 就等于常驻 8 GB；**必须一次拿到连续物理内存**，开机久了碎片多，申请大块会失败。所以在 Windows 上，大页通常只给“启动时一次性预留的池”用，不适合按需分配。
:::

## 7. 大页的账单

大页不是免费的，代价集中在六处：

| 代价 | 量级 / 表现 | 缓解办法 |
| --- | --- | --- |
| 内部碎片 | 只用 2 MB 页里的 100 KB，也占满 2 MB | 只对大块、长生命周期的池启用 |
| 分配延迟 | 2 MB 需要清零，比 4 KB 慢百倍以上；1 GB 页可达毫秒级 | 启动时预热，别在请求路径上分配 |
| 内存碎片 | 系统跑久后连续 2 MB 难找，THP 分配失败 | 用 `compact_memory`、预留 hugetlbfs |
| 后台抖动 | `khugepaged` 周期性扫描合并，抢 CPU 并造成毛刺 | 用 `madvise` 模式，关掉 `always` |
| 不可换出 | 大页常驻，内存压力下变成 OOM 而不是变慢 | 控制池大小，设 cgroup 限额 |
| NUMA 交互 | 大页更难在节点间迁移/均衡 | 先绑节点再分配，见 [/06-numa/allocation](/06-numa/allocation) |

一条经验：**默认不要开大页。** 只有当你证明了两件事——工作集随机访问、且 `dTLB-load-misses` 占比显著——才值得为它付上面的账。

## 8. 测量：证明“是 TLB，不是缓存”

Linux 上，TLB 事件是独立计数器：

```bash
perf stat -e dTLB-loads,dTLB-load-misses,page-faults,cycles ./app
```

输出形态：

```text
     <dTLB-loads>        dTLB-loads
     <dTLB-misses>       dTLB-load-misses       #  <pct>% of all dTLB cache accesses
     <faults>            page-faults
     <cycles>            cycles
```

判据：

| 观察 | 结论 |
| --- | --- |
| `dTLB-load-misses` 占 `dTLB-loads` 超过 5%，且 LLC miss 也高 | 典型的“大工作集 + 4 KB 页”，大页有收益 |
| TLB miss 高但 LLC miss 低 | 数据在缓存里，映射不在 TLB 里——最值得上大页的情形 |
| TLB miss 低 | 别动大页，收益接近零 |
| `page-faults` 在稳态仍很高 | 内存在被反复换入换出或 THP 在合并，先解决这个 |

Windows 没有用户态可读的 TLB miss 计数器，只能做**受控 A/B**：同样的代码路径，一次用 `VirtualAlloc` 普通页，一次用 `MEM_LARGE_PAGES`，固定输入、绑核、重复 10 次取 p50 与 p99。如果 p50 没变而 p99 变好，说明收益主要来自“少了一次 walk 的长尾”，这也是低延迟场景最常见的情况。

## 9. 大页与回收、NUMA 的交互

大页不是独立的一层，它会和另外两套机制打架：

**与页面回收。** 4 KB 页可以被单独换出，内存紧张时内核挑“最冷”的页回收；2 MB 大页要么整体换出，要么整体留下，回收粒度变粗。更麻烦的是**拆分**：当内核需要从一个大页里取出 4 KB（比如 `mprotect` 一部分、或 `MADV_DONTNEED` 一部分），它会把 2 MB 页拆成 512 个小页，此后相当长一段时间里这块内存都回不到大页状态。所以“大页 + 频繁的部分释放”是反模式。

**与 NUMA。** 大页的物理内存在首次触碰时分配，因此**落在哪个节点由当时的执行线程决定**。如果预热线程绑在节点 0、业务线程跑在节点 1，你会得到“大页 + 远端访问”的双重损失：TLB 命中变好了，每次 miss 却更贵。正确顺序是先定节点（`numactl --membind` 或已绑核的预热线程），再 `madvise` 并触碰。

**与 THP 的后台合并。** `khugepaged` 会周期性扫描匿名页，把 512 个相邻 4 KB 页合并成一个大页。合并本身要拷贝 2 MB 并短暂加锁，在低延迟服务上表现为几毫秒一次的毛刺。`madvise` 模式把“要不要合并”交给应用，正是为了避开这种不可控的后台行为。

## 10. 三个常见误解

- **“大页能提高带宽”。** 不能。带宽由通道数与内存控制器决定，大页只减少地址翻译的次数。它能让“因为 TLB 而变慢的访问”恢复到正常带宽，但不会超过正常带宽。
- **“THP 开着就一定有收益”。** `always` 模式下，小对象、短生命周期分配往往分不到大页，反而多付了 `khugepaged` 的扫描成本。很多数据库厂商要求 `never`，原因是可预测性比峰值更重要。
- **“`madvise` 一定成功”。** 内存碎片严重时，`madvise(MADV_HUGEPAGE)` 返回 0 但实际拿到的仍是 4 KB 页——它只是“允许”，不是“保证”。唯一可信的验证是 `AnonHugePages` 计数。

## 11. 决策清单

按顺序问自己：

1. 工作集是否大于 TLB 覆盖范围（4 KB 页下约 6–8 MB）？小于就别考虑大页。
2. 访问是否离散（哈希、树、随机点查）？顺序扫描靠预取就能掩盖 walk 延迟。
3. `dTLB-load-misses` 占比是否超过 5%？没有证据就不动。
4. 能不能接受“整块锁定 + 启动时预留”？不能就选 THP `madvise`，而不是 Windows 式大页。
5. 分配发生在启动阶段还是请求路径上？后者必须预热，否则一次 2 MB 清零就是一次长尾。

## 小结

1. 4 KB 页下地址翻译要过四级页表，TLB 只能覆盖个位数 MB；这是大工作集随机访问变慢的隐藏原因。
2. 2 MB 页把 TLB 覆盖放大 512 倍、把页表砍短一级；1 GB 页再放大 512 倍，但只适合超大常驻池。
3. Linux 有 THP（`always`/`madvise`/`never`）与 hugetlbfs；Windows 走 `MEM_LARGE_PAGES` + `SeLockMemoryPrivilege`，必须整块、锁定、不可分页。
4. 大页的账单是内存浪费、分配延迟、碎片与后台抖动；默认不开，有证据再开。
5. 证据是 `dTLB-load-misses / dTLB-loads` 与 `AnonHugePages`；Windows 上只能做受控 A/B，重点看 p99。
