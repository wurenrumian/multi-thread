---
title: 测量与诊断
description: 用 numastat、numa_maps、perf mem、perf c2c、VTune 和带宽测试证明“确实在跨节点访存”，并给出从现象到结论的五步诊断流程。
---

# 测量与诊断

<span class="chapter-meta">06 / NUMA · 约 17 分钟</span>

## 开篇结论

NUMA 诊断最容易犯的错是**拿一个数字当结论**：看到 `numa_miss` 是 1 万就说“有跨节点问题”。实际上：

- `numa_miss` 统计的是**分配时**的落点偏差，不是运行时的访问分布。一个启动时错配、之后全在本地的进程，`numa_miss` 很高但性能没问题。
- 真正决定性能的是**运行时的访问分布**：每次访存有多少比例落在远端。
- 判断顺序必须是：**进程驻留在哪 → 运行时访问在哪 → 跨节点比例多少 → 这份延迟是否在关键路径上**。

这一页给一套可复用的流程，每一步都有明确的命令、可判读的证据和结论。

## 一、工具分层

| 层次 | 工具 | 回答什么问题 | 开销 |
| --- | --- | --- | --- |
| 系统 | `numastat` | 全局的分配命中/未命中，各节点内存占用 | 极低（读计数器） |
| 进程 | `numastat -p PID` | 这个进程的页分布在各节点多少 MB | 极低 |
| 页 | `/proc/PID/numa_maps` | 每个 VMA 的页落在哪个节点、用的什么策略 | 低（读时遍历页表） |
| 指令 | `perf mem` | 哪条 load/store 产生了远端访问、延迟分布 | 中（采样） |
| 缓存行 | `perf c2c` | 哪个缓存行被多节点共享、谁是伪共享源头 | 高 |
| 带宽 | `mbw` / STREAM | 单节点 vs 跨节点的实际带宽 | 需要独占机器 |
| 综合 | VTune | 内存访问的 local/remote 比例、热点函数 | 中高 |

## 二、五步诊断流程

```mermaid
flowchart TD
    A["现象：p99 抖动 / 吞吐上不去<br/>单核利用率不均"] --> B["① numastat -p PID<br/>页分布是否偏向一个节点"]
    B --> C["② /proc/PID/numa_maps<br/>哪些 VMA 混了节点"]
    C --> D["③ perf mem record<br/>远端访问占多少"]
    D --> E["④ perf c2c / VTune<br/>热点是否在共享缓冲区"]
    E --> F["⑤ 带宽测试<br/>是延迟受限还是带宽受限"]
    F --> G["结论 + 一个可验证的修复"]
    G --> H["复测同一指标<br/>确认改善"]
```

每一步都要能回答“如果证据是 X，结论是什么；如果是 Y，说明什么”。下面逐条给。

### 第 1 步：页分布

```bash
# 在 Linux / WSL2 下运行
numastat -p $(pgrep -f ./server)
```

典型输出（结构示例，数值随进程变化）：

```text
Per-node process memory usage (in MBs) for PID 8123 (server)
                           Node 0          Node 1           Total
                  --------------- --------------- ---------------
Huge                         0.00            0.00            0.00
Heap                        32.00            0.00           32.00
Stack                        0.05            0.03            0.08
Private                   4096.00         1024.00         5120.00
----------------  --------------- --------------- ---------------
Total                     4128.05         1024.03         5152.08
```

判读：

- `Private` 在两节点上都有 → 页混了。**4:1 的比例**说明某个 4 GB 的缓冲区全在节点 0。
- 全部在一侧 → 要么是单线程初始化，要么是 `membind` 生效。区分方法看 `/proc/PID/numa_maps` 里的策略字段。
- `Heap` 很小、`Private` 很大 → 大头是 `mmap` 的匿名映射（容器、`std::vector` 的大块分配走的是 `mmap`，不算 heap）。

::: warning `numastat` 的 hit/miss 不是运行时命中率
系统级 `numastat` 输出的 `numa_hit` / `numa_miss` 是**分配时**的计数：页在节点 N 分配、且触发缺页的 CPU 也在节点 N → `numa_hit`；页在节点 N 分配、但触发缺页的 CPU 在另一节点 → `numa_miss`。

它们完全不反映“之后谁在读这些页”。一个进程在节点 0 分配了全部内存，之后被迁到节点 1 运行，`numa_hit` 依然全是节点 0。**要看运行时访问，必须用 `perf mem`。**
:::

### 第 2 步：定位到 VMA

```bash
# 在 Linux / WSL2 下运行
awk '{ n0=""; n1=""; for(i=1;i<=NF;i++){ if($i ~ /^N0=/) n0=$i; if($i ~ /^N1=/) n1=$i }
       if (n0 != "" && n1 != "") print $1, $2, n0, n1 }' /proc/PID/numa_maps | head -20
```

输出形如：

```text
7f2c00000000 default anon=262144 N0=262144
7f3a40000000 default anon=262144 N0=131072 N1=131072
7f4b80000000 interleave:0-1 anon=524288 N0=262144 N1=262144
```

`numa_maps` 每行的字段：

| 字段 | 含义 |
| --- | --- |
| 第一列 | 该 VMA 的起始虚拟地址 |
| 第二列 | 策略：`default`、`bind:0`、`preferred:0`、`interleave:0-1` |
| `anon=` | 匿名页数量 |
| `file=` | 文件映射的页数量 |
| `dirty=` | 脏页数量（写过） |
| `N0=` `N1=` | 各节点上的页数量 |
| `mapmax=` / `mapped=` | 映射计数，用于判断是否被 `fork` 共享 |

第二列是关键：**它告诉你这块内存本该怎么放**。如果策略是 `default` 而 `N0`、`N1` 各占一半，说明落点由 first touch 决定，且有两个节点的线程碰过它——这是并行初始化的正常结果，也可能是“共享缓冲区”的隐患，取决于使用方式。

### 第 3 步：运行时访问分布

```bash
# 在 Linux / WSL2 下运行，需要 perf 与硬件 PMU 支持
perf mem record -t load -a -g -- ./server       # 只采 load
perf mem report --sort=mem,symbol
```

`perf mem report` 的 `mem` 列会把采样点标记为 `L1 hit` / `L2 hit` / `L3 hit` / `Local RAM` / `Remote RAM` 等。**看 `Remote RAM` 占所有 RAM 访问的比例**：

```text
# 示意输出（列宽与实际略有差异）
     0.42%  L1 hit
     1.85%  L2 hit
    12.30%  L3 hit
    60.10%  Local RAM
    25.33%  Remote RAM       ← 关键数字
```

判读标准（经验值，随负载类型差异很大）：

| Remote RAM 占比 | 判断 |
| --- | --- |
| < 5% | 基本健康，不用管 |
| 5–15% | 有优化空间，先确认热点是否在关键路径上 |
| 15–40% | 明显有问题，通常是共享缓冲区或初始化错配 |
| > 40% | 结构性问题，改分配/分片，而不是调参数 |

如果机器不支持 `perf mem`（部分虚拟机和 AMD 平台需要 IBS），退回到 `numastat` 的差分 + `numa_maps` 的组合，精度差但方向对。

### 第 4 步：是不是共享热点

`perf mem` 只告诉你“哪里远端”，不告诉你“为什么”。如果远端访问集中在少数几个函数上，问题通常是**多节点共享同一批缓存行**：

```bash
# 在 Linux / WSL2 下运行
perf c2c record -u -- ./server
perf c2c report --stats
```

`perf c2c` 的核心是 `HITM`（hit modified）计数：一个核读到“被另一个核修改过的缓存行”，说明这行在被多核争用。再看 `Node` 列：**同一行被不同节点的核争用**，就是跨节点伪共享。这类问题比普通伪共享贵得多——一致性流量要过互连。

```text
# 示意输出
=================================================
            Trace Event Information
=================================================
  Total records                     :     842133
  Loaded records                    :     610244
  Stores records                    :     231889
  HITM                              :       8412    ← 越高越糟
```

处理方式见 [03 章的伪共享](/03-memory-model/false-sharing)：把共享计数器拆成每节点一份，最后汇总。

### 第 5 步：延迟受限还是带宽受限

最后一步决定“该优化什么”：

```bash
# 在 Linux / WSL2 下运行，先装 mbw
# 本地：CPU 和内存都在节点 0
numactl --cpunodebind=0 --membind=0 mbw -n 5 1024

# 跨节点：CPU 在节点 0，内存在节点 1
numactl --cpunodebind=0 --membind=1 mbw -n 5 1024
```

`mbw` 会输出 `MEMCPY`、`DUMB`、`MCBLOCK` 三种方法的带宽（MiB/s）。关键看**跨节点相对本地的比例**：

- 带宽掉到本地的 **50–70%** → 带宽受限。加线程没用，因为互连先饱和。要减少跨节点流量（分片、复制数据）。
- 带宽基本持平、但单次延迟明显升高 → 延迟受限。增加并发能掩盖延迟，但 p99 会变差。要改局部性。

同样的判断也可以用 STREAM 或 `numactl --hardware` 配合自写循环做，但 `mbw` 更省事，且它跑的是纯 memcpy，噪声小。

## 三、Windows 上能做什么

必须直说：**Windows 没有 `numastat`、没有 `numa_maps`、没有 `perf mem`**。可用的手段只有：

| 手段 | 能力 | 局限 |
| --- | --- | --- |
| `GetNumaAvailableMemoryNodeEx` | 每节点可用内存，判断落点 | 只有总量，没有进程级 |
| 进程工作集 / 私有字节 | 判断页是否已经分配 | 不区分节点 |
| ETW（`Microsoft-Windows-Kernel-Memory`） | 缺页、硬错误计数 | 需要自己解析，粒度粗 |
| VTune（Windows 版） | 内存访问分析、local/remote 比例 | 需要安装，且依赖 PMU 支持 |
| 自建基准 | 用 `VirtualAllocExNuma` 分配、指针追逐测延迟 | 只能测自己写的代码 |

最实用的组合是：**VTune 看 remote 比例 + 自己写的指针追逐测延迟**。指针追逐的代码在 [首次触碰](./first-touch)里，把 walker 绑到节点 A、内存在节点 B 分配，就能量出这台机器的远程代价。本机只有一个节点，这个对比做不出来。

## 四、完整案例：p99 抖动

一个虚构但典型的场景，把五步串起来。

**现象**：一个 16 线程的查询服务，双路机器，p50 稳定在 2 ms，p99 在 8–25 ms 之间跳，CPU 利用率两节点不均（节点 0 的核基本跑满，节点 1 的核在 30% 上下）。

**① 页分布**

```bash
numastat -p $(pgrep -f queryd)
# 摘要：Node 0 ≈ 14336 MB，Node 1 ≈ 1024 MB
```

结论：14 GB 在节点 0，1 GB 在节点 1。比例 14:1，而线程是两节点均匀分布的——**内存几乎全在一侧**。

**② VMA 级**

```bash
grep -E 'N0=.*N1=|N1=.*N0=' /proc/PID/numa_maps
# 7f... default anon=3670016 N0=3670016          ← 14 GB 索引，全在节点 0
# 7f... default anon=262144  N0=131072 N1=131072 ← 1 GB 工作区，正常对半
```

结论：索引是启动时**单线程加载**的，落点全在加载线程所在的节点 0。工作区是并行初始化的，分布正常。

**③ 运行时访问**

```bash
perf mem report --sort=mem,symbol | head -20
# 摘要：38% Remote RAM，集中在 index_lookup()
```

结论：查询线程在节点 1 上，每次查索引都要跨节点。**这就是 p99 抖动的来源**：节点 0 的 IMC 承担了全部索引流量，队列一长，尾部延迟就炸。p50 不受影响，因为中位数落在缓存命中的那部分查询上。

**④ 共享热点**

```bash
perf c2c report --stats
# 摘要：HITM 很低（< 100）
```

结论：不是伪共享，是**单纯的远端读取**。所以不需要拆缓存行，需要改数据布局。

**⑤ 带宽判断**

```bash
numactl --cpunodebind=0 --membind=0 mbw -n 5 512
numactl --cpunodebind=0 --membind=1 mbw -n 5 512
```

结论：跨节点带宽约为本地的 55%。**带宽受限**，加线程无用。

**修复与复测**：把索引按节点复制一份（14 GB × 2 需要 28 GB，机器有 256 GB，可行），每个节点用自己的副本，`VirtualAllocExNuma` / `numa_alloc_onnode` 按节点分配 + 该节点线程初始化。复测：

```bash
numastat -p $(pgrep -f queryd)
# 摘要：Node 0 ≈ 15360 MB，Node 1 ≈ 15360 MB    ← 对称了
perf mem report --sort=mem | grep -i remote
# 摘要：2.1% Remote RAM                        ← 从 38% 降到 2%
```

p99 是否改善，取决于索引读取是否真的是瓶颈——**这一步必须实测，不能假设**。如果 p99 没动，说明瓶颈在别处（锁、网络、GC），NUMA 只是“顺带变好了”。

::: tip 复制的成本要算清
索引复制一份，内存占用翻倍，启动时间翻倍，更新时要同步两份。对只读索引这是划算的；对频繁更新的数据，正确的做法是**分片**（每个节点只放自己负责的那部分），不是复制。
:::

## 五、诊断清单

按顺序问自己五个问题，任何一个答不上来就先补测量：

1. 这台机器有几个节点？每节点多少 CPU、多少内存？（`numactl --hardware`）
2. 我的进程的页分布在几个节点上？比例是多少？（`numastat -p`）
3. 哪些 VMA 混了节点？它们的策略是什么？（`numa_maps`）
4. 运行时的远端访问占多少？集中在哪个函数？（`perf mem`）
5. 这部分延迟在关键路径上吗？修好它能改善 p99 吗？（对照实验）

## 六、陷阱

::: warning 五个会让测量结论跑偏的操作
1. **不差分就读计数器**。`numa_hit` / `numa_miss` / `numa_pages_migrated` 都是**累计值**，从开机算起。必须记录两次读数再相减，否则你看到的是历史，不是现在。
2. **在容器里测宿主**。容器里的 `/proc/numa_maps` 只反映容器可见的页；`numastat` 看到的是全机。两者对不上是正常的。
3. **`perf mem` 的采样偏差**。它的采样率有限，短时间运行的小进程可能采不到足够的样本，`Remote RAM` 比例会乱跳。至少跑够几十秒或几百万次访问。
4. **大页让统计变粗**。2 MiB 大页在 `numa_maps` 里算 512 个页，但迁移时是一次整体搬。页数比例看起来没问题，实际粒度可能很差。
5. **带宽测试要独占机器**。`mbw` 跑的时候如果别的进程在抢内存带宽，测出来的是“两个进程抢带宽”，不是你的代码的性能。
:::

## 小结

- **`numastat` 的 hit/miss 是分配时的账，不是运行时的分布**；判断性能要看 `perf mem` 的 `Remote RAM` 比例。
- 诊断顺序：**页分布 → VMA → 运行时比例 → 共享热点 → 延迟/带宽**，每一步都有明确的判读标准。
- `Remote RAM` 超过 15% 就该动手，超过 40% 说明结构错了，调参数没用。
- 带宽掉到本地的 50–70% 是**带宽受限**，加线程无效；带宽持平但延迟升高是**延迟受限**，可以靠并发掩盖，但 p99 会变差。
- Windows 上工具链弱得多，能用的只有 `GetNumaAvailableMemoryNodeEx`、VTune 和自建基准。
- 修复后必须**复测同一个指标**，并确认它确实改善了 p99——NUMA 变好不等于业务变快。
