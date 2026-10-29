---
title: 调度与自动平衡
description: 内核的 NUMA balancing 怎么工作、代价在哪、什么时候会误判；线程与内存同节点的原则、NUMA-aware 线程池、TBB 的 task_arena::constraints 与 Seastar 的每核一节点做法。
---

# 调度与自动平衡

<span class="chapter-meta">06 / NUMA · 约 17 分钟</span>

## 开篇结论

你把页放对了，线程还是会跑偏。调度器可以在任意时刻把线程迁到另一个节点，而页不会跟着走，于是几微秒之内，一个本来本地的访问变成了远程。

Linux 对此的答案是 **NUMA balancing（自动 NUMA 平衡）**：内核定期撤销页表项、用缺页异常采样访问位置，然后决定“把页搬过去”还是“把线程搬过去”。它能修好大部分“忘了管 NUMA”的程序，代价是**额外的缺页、TLB shootdown、以及按 2 MiB 粒度搬大页**。

三条结论：

1. **默认开着，别急着关**。它对“线程固定、内存固定、只是启动时放错了”的场景非常有效，是零成本的兜底。
2. **它对共享缓冲区会来回搬**。两个节点上的线程交替访问同一块数据时，页会在两个节点之间 ping-pong，每次搬都是 2 MiB 的复制加 TLB 失效。
3. **能静态确定归属的，就不要交给它**。线程与工作集同节点、按节点分片，是比自动平衡更可靠的结构。

## 一、它到底在做什么

```mermaid
flowchart TD
    A["task_numa_work 周期触发<br/>（每个任务，默认 1s 起）"] --> B["扫描该任务的 VMA<br/>把页表项改成 PROT_NONE"]
    B --> C["线程下次访问 → 缺页陷阱<br/>（numa_hint_faults +1）"]
    C --> D["记录访问发生在哪个节点<br/>累加到任务的 numa_faults"]
    D --> E{"采样够了？"}
    E -- 否 --> A
    E -- 是 --> F["比较各节点的访问次数<br/>与页实际所在节点"]
    F --> G{"页放错了<br/>且分数超过阈值？"}
    G -- 是 --> H["migrate_pages<br/>（4 KiB 页或 2 MiB 大页）"]
    G -- 否 --> I["迁移线程本身<br/>让它靠近自己的工作集"]
    H --> A
    I --> A
```

关键点：**它不是“跟踪每次访问”，而是“周期性采样”**。`PROT_NONE` 陷阱只会命中每个页一次（陷阱后恢复权限），所以开销和页数成正比，不和访问次数成正比。

| 阶段 | 做了什么 | 代价 |
| --- | --- | --- |
| 扫描 | 遍历 VMA、改页表项 | 内核 CPU 时间，按 `scan_size_mb` 分段 |
| 陷阱 | 一次缺页异常 | 每次约 1–2 µs（含内核路径） |
| 迁移页 | `migrate_pages` | 复制 4 KiB 或 2 MiB + TLB shootdown |
| 迁移线程 | `migrate_task_to` / 改 CPU | 缓存冷了，重新预热 |

内核的统计计数器都在 `/proc/vmstat` 里，名字很直白：

```bash
# 在 Linux / WSL2 下运行
grep -E '^numa_' /proc/vmstat
# 以下是示例输出，数值随负载与运行时长变化
# numa_hit 4821394
# numa_miss 10932
# numa_foreign 10932
# numa_interleave 0
# numa_local 4821394
# numa_other 0
# numa_pte_updates 220144     ← 被改成 PROT_NONE 的页表项数
# numa_hint_faults 18320      ← 采样命中的缺页次数
# numa_hint_faults_local 15904
# numa_pages_migrated 871     ← 真正搬了页的次数
```

::: warning WSL2 的内核通常没有编进自动平衡
在本机的 WSL2 内核（`6.18.54.1-microsoft-standard-WSL2`）上，`/proc/vmstat` 里只有 `numa_hit`、`numa_miss`、`numa_foreign`、`numa_interleave`、`numa_local`、`numa_other` 这六项：**`numa_pte_updates`、`numa_hint_faults`、`numa_pages_migrated` 以及 `/proc/sys/kernel/numa_balancing` 都不存在**，因为这份内核没有开启 `CONFIG_NUMA_BALANCING`。上面的输出来自一台开启了该特性、通常也不止一个节点的 Linux 机器，**不是本机验证的结果**。看到文件缺失不是配置错了，是特性没编进内核；要在 WSL2 里做这组实验，得换发行版内核或上裸金属。
:::

`numa_pages_migrated` 是最该盯的数字：它长期增长，说明内核在不停搬页——**要么你的程序有共享热点，要么策略配错了**。

## 二、开关与参数

```bash
# 在 Linux / WSL2 下运行（WSL2 的内核里通常没有这个文件，见上一节）
cat /proc/sys/kernel/numa_balancing        # 1 = 开
echo 0 | sudo tee /proc/sys/kernel/numa_balancing   # 临时关（重启失效）
```

永久关闭要改内核启动参数 `numa_balancing=disable`，或写 `sysctl.conf`。相关可调项（`/proc/sys/kernel/` 下）：

| 参数 | 默认 | 含义 | 调大/调小的后果 |
| --- | --- | --- | --- |
| `numa_balancing_scan_delay_ms` | 1000 | 任务创建后多久开始扫描 | 调大：短生命周期任务完全不扫描，省开销 |
| `numa_balancing_scan_period_min_ms` | 1000 | 两次扫描的最小间隔 | 调大：反应变慢，开销降低 |
| `numa_balancing_scan_period_max_ms` | 60000 | 最大间隔（稳定后拉长） | 调小：持续采样，开销升高 |
| `numa_balancing_scan_size_mb` | 256 | 每次扫描的地址范围 | 调大：大内存进程反应更快，单次开销更高 |
| `numa_balancing_settle_count` | 4 | 连续几次采样一致才认为稳定 | 调大：更保守，更少搬页 |

这些参数的共同特征是：**它们在做“反应速度 vs 开销”的权衡，不是在修 bug**。盲目调参通常只是把问题从“搬得太勤”换成“搬得太晚”。

## 三、什么时候它会误判

自动平衡的判据是“这个任务最近在哪个节点上访问得最多”。四类场景会让它判断失误：

**1. 短生命周期任务。** 一个跑 3 ms 的请求线程，`scan_delay` 是 1 s，内核还没开始采样它就结束了。此时它不会做任何事——这反而是好事。但如果这个线程碰巧触发了邻居任务的扫描窗口，就会被计入统计，产生噪声。

**2. 共享只读缓冲区。** 两个节点上各有 16 个线程读同一块 4 GB 索引。每个节点的访问次数接近，分数差永远不过阈值，于是页留在原地不动——**正确**。但如果读的分布是 60/40，内核会尝试把页搬到 60% 那侧，下一次采样又变成 55/45，再搬回来。这就是 **ping-pong**，`numa_pages_migrated` 持续增长而性能毫无改善。

**3. 大页迁移。** 2 MiB 大页迁移要复制 2 MiB 并让 512 个页表项失效。在 THP 开启的机器上，一次误判的代价是 4 KiB 页的 512 倍。经验上，**THP + 密集写共享数据 + 自动平衡**是最差的组合之一。

**4. 显式策略与自动平衡打架。** 由 `MPOL_BIND` / `MPOL_INTERLEAVE` 管理的内存，内核通常不会自动搬（会判定“这块内存受显式策略管辖，不该由启发式改”），但**采样和解陷照常发生**——开销照付，收益为零。另一边，**`numactl --membind` 设的是整个进程的默认策略**，在 `fork` 之后、或者被 `set_mempolicy` 覆盖之后创建的子线程可能落在别的策略上，于是同一进程里一半内存受控、一半由内核摆布。这种“半自动”状态最难查。

::: warning 关掉自动平衡不是优化
`echo 0 > /proc/sys/kernel/numa_balancing` 能让 `numa_pages_migrated` 归零，但也会让所有“启动时放错”的页永远错下去。先确认你的程序**已经显式绑定了线程和内存**，再考虑关它。顺序反了，你会用“少了一次搬页”换“全程远程访存”。
:::

## 四、线程与内存同节点

抛开内核的自动机制，正确的结构只有一句话：**一个工作单元（线程或线程组）的代码、栈、热数据，应该在同一个节点上**。

```text
错误结构：所有线程共享一块大缓冲区
  节点 0 线程 ──┐
  节点 1 线程 ──┼──► 同一块 4 GB 数组（页只能在一个节点上）
  节点 0 线程 ──┤
  节点 1 线程 ──┘
  结果：一半线程远程；自动平衡会把页来回搬

正确结构：按节点分片
  节点 0 线程 ──► 分片 0（页在节点 0）
  节点 1 线程 ──► 分片 1（页在节点 1）
  结果：全员本地；跨节点只发生在“汇总”阶段，可以批量、异步
```

分片的三个要点：

1. **分片键的选择决定均衡**。按 `hash(key) % node_count` 分，热 key 会倾斜；按范围分，热点区间会倾斜。生产上通常用“一致性哈希 + 定期 rebalance”，但那属于分布式系统范畴，单机内按线程 id 或请求来源分就够了。
2. **跨分片访问要批量**。一次跨节点访问 64 字节和一次跨节点访问 64 KB，延迟差不多，带宽差 1000 倍。把“逐个查远端”改成“收集一批 key，一次拉回”。
3. **汇总是天然的跨节点操作**。归并、`reduce`、全局排序的最后一步，一定会有一个线程读所有节点的数据。这一段的成本要单独评估，通常用两阶段（各节点本地聚合 → 主干合并）来压缩。

## 五、NUMA-aware 线程池

把上面两条落成代码，结构是这样的：

```text
main
 ├─ 查询节点数 N 与每节点 CPU 掩码
 ├─ for node in 0..N-1:
 │    ├─ 创建 M 个 worker
 │    ├─ 每个 worker: SetThreadGroupAffinity(节点 node) / sched_setaffinity
 │    ├─ 每个 worker: set_mempolicy(MPOL_BIND, node)   ← 关键
 │    └─ 每个 worker: 预热自己节点的内存池
 ├─ 任务入队时带上 node 提示
 └─ worker 只从自己节点的队列取任务
```

两个容易做错的地方：

- **队列也要分节点**。如果所有 worker 抢同一个全局队列，任务会被任意节点取走，任务的输入数据却在自己节点的内存里——白分片。要么每节点一个队列，要么在任务里带 `preferred_node`，由调度器按节点派发。
- **`set_mempolicy` 必须在 worker 内部调用**。在线程创建之前由 `main` 调用，只影响 `main` 自己；线程创建之后，新线程继承的是**创建者当时的策略**，在 Linux 上这个继承关系是有定义的，但依赖它很脆——在 worker 的第一行显式设置，最可靠。

Windows 上没有 `set_mempolicy`，等价物是“所有分配都走 `VirtualAllocExNuma(node)`”，也就是每个 worker 使用**自己的节点专属池**，池的底层内存都在创建时指定了节点。语义更死板，但更好推理。

## 六、TBB 的 `task_arena::constraints`

oneTBB 提供了库层面的节点约束。`task_arena` 可以声明“我只用某个 NUMA 节点上的核”：

```cpp
// 需要 oneTBB 2021 及以上（numa_id 约束），本机未安装该库，此段未编译验证
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/task_arena.h>

#include <vector>

void process_shard(std::vector<float>& data, int node) {
  // 约束：只在 node 上跑，最多 8 个线程
  tbb::task_arena arena(tbb::task_arena::constraints{}
                            .set_numa_id(node)
                            .set_max_concurrency(8));

  arena.execute([&] {
    tbb::parallel_for(std::size_t{0}, data.size(), [&](std::size_t i) {
      data[i] = data[i] * 2.0f + 1.0f;
    });
  });
}
```

要点：

- `set_numa_id(n)` 让 arena 的 worker 绑定到节点 `n` 的 CPU 上（TBB 内部调用 `numa_node_id` 相关的亲和性设置）。
- **arena 的约束管线程，不管内存**。`data` 的页在哪里，仍然由谁触碰决定。要完整，得配合 `tbb::allocator` 或自己按节点分配。
- 每个节点一个 arena、每 arena 一个 `max_concurrency`，主线程通过 `arena.execute` 投递。**不要在任务内部嵌套创建 arena**，容易过度订阅。
- 全局还有 `tbb::global_control`（`max_allowed_parallelism`）控制总并行度，两者别冲突。

## 七、Seastar 的做法

Seastar 把“线程与内存同节点”直接写进了运行时模型：

- **每核一个 reactor（shard）**，一个核一个线程，不共享内存、不用锁（share-nothing）。
- **shard 之间用消息传递**，跨 shard 调用要显式 `smp::submit_to(shard, fn)`，代价可见、可计量。
- **内存按 shard 分配**，启动时每个 shard 在自己的节点上预留堆，并使用大页，于是“哪个 shard 在哪个核、碰哪块内存”是同一件事。
- 启动参数就体现了这一点：`--cpuset 0-15`（允许的核）、`--smp`（shard 数）、`--num-io-queues`（每 shard 的 io 队列数）。默认每个 shard 绑定自己那颗核，不需要额外的开关。

为什么它值得单独提：**它把第 06 和 07 章的内容变成了默认前提**。当你的每个线程只碰自己的数据、跑在自己的核上、内存来自自己的节点时，NUMA 问题不是“被优化掉了”，而是“在结构上不可能发生”。代价是灵活性：跨 shard 的共享状态必须显式设计，垃圾回收、全局索引这类需求会很难写。

对多数团队，务实的路线是“Seastar 的结构 + 普通线程池的实现”：按节点分片、每分片一个队列、每分片独立的池，而不是引入整个框架。

## 八、配置建议

| 场景 | 建议 | 风险 |
| --- | --- | --- |
| 单进程、内存 < 单节点容量、线程数 ≤ 单节点核数 | `--cpunodebind=0 --membind=0`，关掉自动平衡 | 节点 0 的核被其他进程占用时没有退路 |
| 多线程服务、工作集 > 单节点容量 | 按节点分片 + 每节点池 + 自动平衡开着 | 分片不均会导致一个节点先满 |
| 只读大索引、所有线程都读 | `--interleave=all`，关自动平衡 | 延迟上升，但带宽和稳定性最好 |
| 延迟敏感的请求处理 | 绑核 + 绑内存 + 关自动平衡 + 预热 | 失去调度弹性，突发流量无处可去 |
| 批处理 / ETL | 不绑，让自动平衡工作 | 跨节点流量大，但实现简单 |
| 容器内 | `cpuset.cpus` + `cpuset.mems` 同时限定 | 只限 CPU 不限内存，`mbind` 会 `EINVAL` |
| 数据库 buffer pool | 每节点独立实例（NUMA-aware 的 buffer pool） | 跨实例的页面置换策略要统一 |

一条通用原则：**先测量，再绑定**。没有 `numastat` / `perf mem` 的证据就绑，往往只是把“随机变慢”变成“稳定变慢”。

## 九、测量与验证

```bash
# 在 Linux / WSL2 下运行
# ① 自动平衡到底搬了多少页
grep numa_pages_migrated /proc/vmstat

# ② 每 5 秒采一次，看是否持续增长（持续增长 = 在 ping-pong）
while true; do grep -E 'numa_(pages_migrated|hint_faults)' /proc/vmstat; sleep 5; done

# ③ 进程级的节点命中分布
numastat -p $(pgrep -f ./server)
```

判读：

- `numa_hint_faults` 高、`numa_pages_migrated` 低 → 采样在工作，但判定“不用搬”，说明布局基本正确。
- 两者都高、且持续增长 → 在来回搬，检查是否有共享热点或大页被反复迁移。
- `numa_pages_migrated` 为 0、`numa_miss` 很高 → 自动平衡被关了，或者内存被 `MPOL_BIND` 固定住，跨节点访存是“设计如此”。

Windows 上没有自动平衡的等价机制，也没有 `numa_balancing` 开关：**线程迁移完全由调度器按负载决定，内存不会跟着线程走**。所以在 Windows 上，“绑核 + 按节点分配”是唯一可靠的做法，没有兜底。

## 小结

- 自动平衡的工作方式是**周期性采样 + 缺页陷阱 + 迁移页或线程**，开销和页数成正比，不和访问次数成正比。
- 它会误判：短命任务、共享缓冲区（ping-pong）、大页迁移、与显式策略冲突。
- `numa_pages_migrated` 持续增长是“有问题”的最强信号，比任何单次延迟数字都可靠。
- 正确结构是**按节点分片**：线程、栈、热数据、队列、内存池都在同一节点，跨节点只发生在批量的汇总阶段。
- TBB 的 `task_arena::constraints` 管线程不管内存；Seastar 用 share-nothing 把两者绑死，代价是灵活性。
- **先测量再绑定**，否则只是把随机问题变成稳定问题。
