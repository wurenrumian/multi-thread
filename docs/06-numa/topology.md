---
title: 拓扑：socket、die、node 与 core
description: 把机器真实的 NUMA 拓扑读出来：距离矩阵、numactl --hardware、lscpu、Windows 节点与处理器组、hwloc，以及 SMT 与共享缓存的关系。
---

# 拓扑：socket、die、node 与 core

<span class="chapter-meta">06 / NUMA · 约 16 分钟</span>

## 开篇结论

NUMA 优化不能靠猜。同一段代码在双路 Xeon、单路 EPYC、笔记本上的行为完全不同，因为它们的“节点”根本不是一回事。这一页给三件事：

1. **四个层次的含义**：socket（插槽）是封装，die（裸片）是硅片，node 是**内核用来做分配决策的单元**，core 是执行单元。只有 node 这一层对内存分配有意义。
2. **怎么把机器读出来**：Linux 用 `numactl --hardware` 和 `lscpu`，Windows 用 `GetNumaHighestNodeNumber` / `GetNumaNodeProcessorMaskEx`，跨平台用 hwloc。
3. **距离矩阵怎么读**：矩阵里的 `10` 是本地、`21` 是一跳远程，但**它是相对值，不是纳秒**。

先记住一句话：**节点数不等于插槽数**。BIOS 里的 SNC / NPS 开关能把一个插槽切成 2 个或 4 个节点，反过来虚拟化层也能把多个节点合并。所以永远现场读，不要背型号。

## 一、四个层次

```text
┌─ socket（插槽）───────────────────────────────┐
│  物理封装，一块 CPU 的陶瓷基板                  │
│  ┌─ die 0（裸片）──────────┐  ┌─ die 1 ─────┐ │
│  │  L3 + IMC + 若干 core   │  │  L3 + IMC   │ │
│  │  ┌─ core 0 ─┐ ┌ core 1 ┐│  │             │ │
│  │  │ ALU/L1/L2│ │        ││  │             │ │
│  │  └──────────┘ └────────┘│  └─────────────┘ │
│  └─────────────────────────┘                  │
└───────────────────────────────────────────────┘
        │                    │
      DRAM 通道 A          DRAM 通道 B
```

| 层次 | 是什么 | Linux 里的对象 | Windows 里的对象 | hwloc 对象 |
| --- | --- | --- | --- | --- |
| socket | 物理插槽 / 封装 | `physical package` | processor group（近似） | `Package` |
| die | 一块硅片，有独立 L3 和 IMC | NUMA node（通常 1:1） | NUMA node | `Die` / `NUMANode` |
| node | 内核的分配与调度单元 | `node0`, `node1` … | node number（0 起） | `NUMANode` |
| core | 执行单元，含 L1/L2 | `cpu 0`…`cpu N`（含 SMT 兄弟） | 逻辑处理器 | `Core` / `PU` |

三个必须搞清的关系：

- **node ↔ die**：大多数情况下一个 die 就是一个 node，但 NPS4 / SNC2 会把一个 die 切成多个 node，每个 node 分到一部分 LLC 切片和内存通道。此时 **L3 不再完整共享**（每个 node 主要用自己那部分切片），但跨 node 的数据仍留在硅片内、不必走互连，所以代价明显小于跨 die。这也是“看距离矩阵会高估代价”的常见情形。
- **node ↔ socket**：NPS1 时 1:1，NPS2/4 时一个 socket 多个 node。
- **node ↔ core**：一个 node 包含若干 core（连同它们的 SMT 兄弟）。**同一个 node 内的核之间访存是对称的**，只有跨 node 才有差别。

::: tip 一个 node 至少要满足什么
内核文档的定义是：一个 node 内的 CPU 到本地内存的访问代价相同。它不要求 node 有自己的内存控制器——纯计算节点（无本地内存）在某些 ARM 服务器上存在，`numactl --hardware` 会显示 `free: 0 MB`。
:::

## 二、距离矩阵

Linux 把节点间代价抽象成一张对称矩阵，本地固定为 `10`，其他值是和本地的比值放大 10 倍。下面是**双路机器上的典型结构**（结构示例，实际数值随机型变化）：

```text
$ numactl --hardware
available: 2 nodes (0-1)
node 0 cpus: 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23
node 0 size: 128000 MB
node 0 free: 96000 MB
node 1 cpus: 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47
node 1 size: 128000 MB
node 1 free: 101000 MB
node distances:
node   0   1
  0:  10  21
  1:  21  10
```

读法：

- `10` 表示“从节点 0 的 CPU 访问节点 0 的内存”，这是基准，永远是 10。
- `21` 表示另一跳的代价被估为本地 2.1 倍。**这是内核给的启发式权重，用于 `numa_balancing` 打分和调度器选节点，不是测量出来的延迟。** 不要拿它去算“远程是 21 ns”。
- 四路机器上会出现 `32` 这种两跳的值，中间要经过第三个 socket。
- 距离矩阵形式上允许不对称（少数固件的 ACPI 表就是这样），内核按实际方向使用，不会强制对称化。

判断“这台机器值不值得做 NUMA 优化”，看两件事：**node 数 > 1**，且**矩阵里有 > 10 的值**。只有一个 node，本章后面的所有策略都退化成无操作。

## 三、Linux：一次读全

```bash
# 在 Linux / WSL2 下运行
numactl --hardware        # 节点、每节点 CPU、内存大小、距离矩阵
lscpu | grep -i numa      # 只看 NUMA 摘要
numactl --show            # 当前进程的策略（不是硬件）
cat /sys/devices/system/node/node0/cpulist    # 节点 0 的 CPU 列表（紧凑写法）
cat /sys/devices/system/node/node0/meminfo    # 节点 0 的内存明细
```

`lscpu` 的 NUMA 段长这样（结构示例）：

```text
NUMA:
  NUMA node(s):           2
  NUMA node0 CPU(s):      0-23
  NUMA node1 CPU(s):      24-47
```

`lscpu -e=CPU,NODE,SOCKET,CORE,ONLINE` 会给出逐 CPU 的归属，这是写绑核代码时真正要用的表：

```text
CPU NODE SOCKET CORE ONLINE
  0    0      0    0    yes
  1    0      0    1    yes
  ...
 24    1      1    0    yes
```

注意 `NODE` 列和 `CORE` 列：**同一个 `CORE` 号在不同 node 上会重复出现**（core 号是 socket 内编号），所以“绑到 core 3”这种说法必须带上 node 或 socket 才有意义。

## 四、Windows：节点与处理器组

Windows 有两套并行的概念，很容易混：

- **NUMA node**：内存亲和性的单位，编号从 0 开始，`GetNumaHighestNodeNumber` 给上界。
- **processor group**：调度器一次能看到的最大 64 个逻辑处理器的集合。超过 64 个逻辑 CPU 的机器必然有多个组。

两者的关系不是 1:1：**一个组里可以有多个 node**（常见，比如两个节点各 32 个逻辑 CPU 挤在一个组里），**一个 node 的逻辑处理器也可能跨两个组**（节点超过 64 个逻辑 CPU 时）。所以 `GetNumaNodeProcessorMaskEx` 返回的是 `GROUP_AFFINITY`（组号 + 该组内的 64 位掩码），而不是一个裸掩码。只用 `GetNumaNodeProcessorMask`（旧 API，只返回 `ULONGLONG`）在超过 64 逻辑 CPU 的机器上会丢掉信息。

下面这段在**本机可以直接编译运行**：

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <vector>

int main() {
  ULONG highest = 0;
  if (!GetNumaHighestNodeNumber(&highest)) {
    std::printf("GetNumaHighestNodeNumber failed: %lu\n", GetLastError());
    return 1;
  }

  const unsigned groups = GetActiveProcessorGroupCount();
  const unsigned cpus =
      static_cast<unsigned>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
  std::printf("highest node number: %lu\n", highest);
  std::printf("processor groups: %u, active processors: %u\n", groups, cpus);

  for (ULONG node = 0; node <= highest; ++node) {
    GROUP_AFFINITY mask{};
    if (!GetNumaNodeProcessorMaskEx(static_cast<USHORT>(node), &mask)) {
      // 节点编号可能不连续：热插拔或固件留下的空洞，不是错误
      std::printf("node %lu: no processor mask (%lu)\n", node, GetLastError());
      continue;
    }

    ULONGLONG free_bytes = 0;
    GetNumaAvailableMemoryNodeEx(static_cast<USHORT>(node), &free_bytes);

    std::vector<int> cpus_in_node;
    for (int bit = 0; bit < 64; ++bit) {
      if (mask.Mask & (1ull << bit)) cpus_in_node.push_back(bit);
    }

    std::printf("node %lu: group %u, %zu logical cpu(s), free %llu MiB, cpus:",
                node, static_cast<unsigned>(mask.Group), cpus_in_node.size(),
                free_bytes >> 20);
    for (int cpu : cpus_in_node) std::printf(" %d", cpu);
    std::printf("\n");
  }
  return 0;
}
```

编译与在本机的真实输出：

```powershell
clang++ -std=c++23 -O2 numa_topo.cpp -o numa_topo.exe
.\numa_topo.exe
```

```text
highest node number: 0
processor groups: 1, active processors: 20
node 0: group 0, 20 logical cpu(s), free 4276 MiB, cpus: 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19
```

i7-13650HX 是单 socket、单内存控制器，所以只有一个节点、20 个逻辑 CPU 全在一个组里、掩码是全 1。`free` 是“该节点当前可用的物理内存”，会随系统负载变化，每次跑都不一样。

::: warning 最大编号不等于节点个数
`GetNumaHighestNodeNumber` 返回的是**最大编号**，不是节点个数。硬件保留的编号可能中间断档，所以循环要用 `<=` 并处理查询失败，不要写成 `nodes = count` 然后按 `0..count-1` 索引。内核文档里对应的说法是“node 编号不一定连续”。
:::

## 五、hwloc：跨平台的一张图

手写枚举只能在单平台跑。要一次看清 core、SMT 兄弟、L3、NUMA node、网卡归属，用 hwloc（MSYS2 下 `pacman -S mingw-w64-clang-x86_64-hwloc`，Linux 下用发行版的 `hwloc` 包）。

```bash
# 在 Linux / WSL2 下运行
lstopo-no-graphics --no-io        # 文本树
hwloc-ls --numa                   # 只显示 NUMA 层次
lstopo topo.png                   # 出一张图
```

文本树的关键是**嵌套关系**，下面是结构示例（真实输出随机器变化）：

```text
Machine (126GB)
  Package L#0
    NUMANode L#0 (63GB)
      L3 L#0 (32MB)
        L2 L#0 (2MB) + L1d L#0 (48KB) + L1i L#0 (32KB) + Core L#0
          PU L#0 (P#0)
          PU L#1 (P#1)
      ...
  Package L#1
    NUMANode L#1 (63GB)
      ...
```

这张树回答了一堆表格回答不了的问题：

- `PU`（processing unit，即逻辑 CPU）挂在哪个 `Core` 下——这是 SMT 兄弟。
- `L3` 挂在 `NUMANode` 还是 `Package` 下——决定这个 L3 是节点独占还是跨节点共享。
- 网卡 / GPU 挂在哪个 `NUMANode` 下——DMA 到远端节点的内存会让一次 IO 的延迟翻倍，这是很多网络服务 p99 高的真实原因。

程序里用 hwloc API 也能拿到同样的信息：`hwloc_get_next_obj_by_type()` 遍历 `HWLOC_OBJ_NUMANODE`，`hwloc_get_numanode_obj_by_os_index()` 把 OS 的节点号映射成拓扑对象。需要写端口无关的绑核方案时，走 [07 章的 hwloc](/07-affinity/hwloc)。

## 六、SMT 与节点内共享缓存

拓扑决定了三件事：**谁能共享缓存、谁能共享带宽、谁在抢同一个 L3**。

以本机 i7-13650HX 为例：6 个 P-core 每个开 2 个 SMT 线程（12 个逻辑核），8 个 E-core 各 1 个（8 个逻辑核），合计 20。24 MB L3 由全部核共享（分片挂环上，逻辑上共享）。

| 关系 | 共享什么 | 并发含义 |
| --- | --- | --- |
| 同一 core 的两个 SMT 兄弟 | L1d / L1i / L2 / 执行单元 | 算力共享，一个跑满另一个就饿；**不要把它们当独立核来定线程数** |
| 同一 E-core 簇（4 个一组） | 簇内 L2 | 簇内任务互相影响，比 P-core 之间更明显 |
| 同一 node 内的所有核 | L3、IMC、内存带宽 | 同一 node 内访存对称，不用区分 |
| 不同 node | 互连链路（UPI / IF） | 远程流量共享一条链路，带宽先饱和 |

工程含义，按重要性排：

1. **线程数按物理核算，不按逻辑核算**。`std::thread::hardware_concurrency()` 在开了 SMT 的机器上返回逻辑核数，计算密集型任务按这个数开线程会多出 40–100% 的线程，收益为零甚至为负。要按 `PhysicalCoreCount`（Windows `GetLogicalProcessorInformationEx` 的 `RelationProcessorCore`）算。
2. **同一 node 内的 SMT 兄弟共享 L2**，把两个高频小任务放到一对 SMT 兄弟上，比放到不同核上更容易互相踩缓存。
3. **LLC 的归属决定“跨 node 但同 die”的代价**。SNC / NPS 打开后，一个 die 内的 LLC 被按 node 切开，跨 node 访问对方那部分切片会更贵，但数据不出硅片，所以仍比跨 socket 便宜得多。只看距离矩阵会高估这类代价，要结合 hwloc 里 `L3` 挂在 `Die` 还是 `NUMANode` 之下判断。

## 七、陷阱

::: warning 拓扑读错的四种典型
1. **把 `nproc` 当节点数**：`nproc` 是逻辑 CPU 数，和 NUMA 无关。
2. **把 `hardware_concurrency()` 当核数**：它含 SMT 兄弟，也不告诉你分组。
3. **虚拟机的拓扑是编出来的**：VMware/Hyper-V 默认只暴露 1 个 node，即使宿主是 4 路。容器里 `/sys/devices/system/node` 通常是宿主的全貌，但你能用的只是 cpuset 给你的那部分。
4. **`numactl --show` 看的是策略不是硬件**：它显示当前进程的 mempolicy，`preferred node: current` 不代表没有 NUMA。
:::

## 八、测量与验证

读完拓扑，用三条命令交叉验证，任何一条对不上就说明读错了：

```bash
# 在 Linux / WSL2 下运行
numactl --hardware | sed -n '/node distances/,$p'   # ① 节点数与距离
lscpu -e=CPU,NODE,SOCKET,CORE | sort -k2 -n | head  # ② CPU → node 归属
hwloc-ls --numa 2>/dev/null | head -20              # ③ 层次与共享缓存
```

Windows 上只有一个可验证的事实：`GetNumaHighestNodeNumber` 的返回值 + 每节点掩码的并集是否等于 `GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)`。如果不等，说明有 CPU 不在任何节点里（虚拟化或固件问题），后续所有绑定都会漏核。

## 小结

- **node 是分配单元**，socket 和 die 是硬件单元；SNC/NPS 能让一个插槽变成多个节点，所以节点数不能从型号推。
- **距离矩阵的 10 / 21 是相对权重，不是纳秒**，只用来判断“值不值得优化”。
- Windows 上节点和处理器组是两套概念，超过 64 逻辑 CPU 时必须用 `GetNumaNodeProcessorMaskEx` 拿 `GROUP_AFFINITY`。
- **同一 node 内访存对称**，跨 node 才有代价；SMT 兄弟共享 L1/L2，不是独立核。
- 本机只有 1 个节点，拓扑代码能跑通，但**跨节点结论在本机无法验证**。

下一步：[首次触碰](./first-touch)——页到底是怎么落到某个节点上的。
