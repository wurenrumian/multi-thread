---
title: NUMA 感知流水线
description: 生产者与消费者如何按节点分组、跨节点投递为什么要显式化、批量与背压怎么配合，以及在单节点机器上如何诚实地做降级实验。
---

# NUMA 感知流水线

<span class="chapter-meta">09 / PRACTICE · 约 15 分钟</span>

流水线（pipeline）是并发里最容易被低估的结构：它不追求「一次算得更快」，而是让每条数据在多个阶段之间流动，每个阶段只做一件事。放到 NUMA 机器上，问题立刻变成：**这条数据在哪个节点被生产、在哪个节点被消费、中间那次交接跨了几次节点**。

本页的实现对应 `examples/09-practice/numa_pipeline.cpp`：

```powershell
.\build\09-practice\numa_pipeline.exe
```

## 一、把「跨节点」变成一次显式的队列操作

在单节点机器上，「远端访问」是一个抽象的 1.5～2 倍延迟系数；在多节点机器上，它是一次你无法从代码里看出来的缓存缺失。流水线的做法是**把隐式的远端访存变成显式的消息投递**：

- 生产者只往「目标节点的队列」里放指针或小对象，不碰目标节点的数据；
- 消费者只从「自己节点的队列」取，取到之后所有访问都是本地的；
- 一次跨节点交接 = 一次队列操作 + 一次数据的所有权转移。

代价是可测量的：跨节点把数据搬过去本身要花钱，但如果消费者要多次访问这块数据，这笔钱只付一次，而不是每次访问都付。

延迟量级（完整的诊断流程见 [NUMA 测量](/06-numa/measurement)）：本地 DRAM 约 80～120 ns，跨节点通常是本地的 1.5～2 倍；一次跨节点的队列投递（含唤醒）通常在微秒量级。**这就是为什么「批量」不是优化，而是前提**：一次交接只有几百纳秒的预算时，你不能为每条消息付一次微秒级的交接成本。

## 二、结构

```mermaid
flowchart LR
  P0["producer 0 / cpu 0 / node 0"] -->|"push 批量"| Q0["queue 节点 0 / 容量 512"]
  P1["producer 1 / cpu 1 / node 0"] -->|"push"| Q0
  P1 -.->|"多节点时投到相邻节点"| Q1["queue 节点 N-1 / 容量 512"]
  Q0 -->|"pop_batch 32"| C0["consumer 0 / cpu 2 / node 0"]
  Q1 -->|"pop_batch 32"| C1["consumer 1 / cpu 3 / node N-1"]
```

四条规则：

1. **队列按节点分片**，数量取 `min(NUMA 节点数, 消费者数)`。单节点机器上就是一条队列，代码路径不变。
2. **生产者挑目标节点**：本示例用 `target = p % active_nodes`，即第 p 个生产者投给第 p 个队列。生产者按 `cpus[p]`、消费者按 `cpus[2 + c]` 的顺序绑核，所以在真正的多节点机器上，`p = 1` 这一路通常就是跨节点投递——这正是要观察的路径。
3. **消费者只消费自己节点的队列**（`home = c % active_nodes`），这样它拿到的数据在物理上离自己最近。注意示例的绑核是按 CPU 编号顺序取的，多节点机器上 `cpus[0..3]` 未必分属不同节点；要让“本地”名副其实，得按节点的 `cpu mask`（`guide::node_cpu_mask()`）挑 CPU。
4. **队列有界**（容量 512），生产者在队满时阻塞——这不是限制，而是让背压可见。

## 三、队列：批量弹出是核心

```cpp
// examples/09-practice/numa_pipeline.cpp（节选）
std::size_t pop_batch(std::vector<T>& out, std::size_t max_batch) {
  std::unique_lock lock(mutex_);
  not_empty_.wait(lock, [this] { return closed_ || !items_.empty(); });
  out.clear();
  const std::size_t want = std::min(max_batch, items_.size());
  out.reserve(want);
  for (std::size_t i = 0; i < want; ++i) {
    out.push_back(std::move(items_.front()));
    items_.pop_front();
  }
  dequeued_ += want;
  if (want != 0) {
    not_full_.notify_all();
  }
  return want;
}
```

`max_batch` 把「每取一条抢一次锁」变成「每取 32 条抢一次锁」。收益不是锁本身变快了，而是**每条消息分摊到的固定成本下降了 32 倍**：加锁、唤醒、上下文切换、甚至缓存行在核之间来回搬的次数，都被摊薄。

`push` 一侧同样有背压：

```cpp
void push(T value) {
  std::unique_lock lock(mutex_);
  not_full_.wait(lock, [this] { return closed_ || items_.size() < capacity_; });
  if (closed_) {
    return;
  }
  items_.push_back(std::move(value));
  ++enqueued_;
  peak_ = std::max(peak_, items_.size());
  not_empty_.notify_one();
}
```

`peak_` 只为了观测：它告诉你队列是否真的顶到过上限。**如果 peak 从来没到过容量，说明背压从未生效，你的「有界」只是纸面上的**。

## 四、本机实测：批量到底省了什么

同一份代码跑两次，只改 `pop_batch` 的批大小：

```text
[batch=1] 100000 items, 15.9015 ms, 6288714 items/s, peak queue depth 512/512
  checksum 4999950000 (expected 4999950000)
queue residence        100000    58600.0    97400.0   114300.0   128600.2   260800.0

[batch=32] 100000 items, 12.2 ms, 8196654 items/s, peak queue depth 512/512
  checksum 4999950000 (expected 4999950000)
queue residence        100000     8000.0    53000.0    79700.0   102500.1   213900.0
```

（为便于阅读，删掉了 `case n p50(ns) …` 表头，以及每行末尾的 `stddev` 列；`queue residence` 一行的数字依次是 n、p50、p95、p99、p999、max。）

测量条件：i7-13650HX（单 NUMA 节点）、20 逻辑核、clang 22 + libc++、`-O3`、2 生产者 + 2 消费者各自绑在 cpu 0/1/2/3、10 万条消息、队列容量 512。

| 指标 | batch=1 | batch=32 | 变化 |
| --- | --- | --- | --- |
| 吞吐 | 6.29 M items/s | 8.20 M items/s | +30% |
| 排队停留 p50 | 58.6 µs | 8.0 µs | −86% |
| 排队停留 p99 | 114.3 µs | 79.7 µs | −30% |
| 峰值队列深度 | 512（顶满） | 512（顶满） | 背压两次都生效 |

这组数字只属于那一次运行。同一台机器上重测，绝对吞吐可以掉一半以上（后台编译、编辑器、别的进程都在抢这 4 颗核），`batch=1` 与 `batch=32` 的先后甚至可能互换——本机就出现过两者倒挂。能拿去用的是方向而不是数值：**批量的收益在排队停留时间上比在吞吐上明显**，以及「调批大小必须同时看 `peak` 和 `residence`」这条方法。

吞吐只涨了 30%，但**排队停留时间降了 7 倍**。这解释了为什么生产环境里批量的收益常常体现在尾延迟而不是吞吐：消费者每次醒来能一次清掉 32 条，队列不容易积压，单条消息的等待时间自然短。反过来，如果业务对单条消息的延迟敏感、而队列长期很浅，那么 `batch=32` 意味着最多要等 32 条凑齐——这就是批量的代价，必须用 `peak` 和 `residence` 两个数一起看。

::: warning 批量不是越大越好
批大小应当适应「生产者速率 × 允许的等待时间」。批太大，单条消息的等待被拉长；批太小，固定成本摊不开。可以先测 p99 停留时间，再看吞吐，两个数都满意的批大小通常只有一个窄区间。
:::

## 五、单节点机器上的降级实验

本机只有 1 个 NUMA 节点，程序会明确告诉你这一点，而不是假装做了远端实验：

```text
=== numa pipeline demo ===
numa nodes: 1, available cpus: 20
[info] 单节点机器：跨节点投递降级为本地投递（示例仍走完整队列路径）
  node 0 cpu mask: 0xfffff
this thread: cpu 3, node 0

  role        pinned  pin_ok  cpu(start->end)  node(start->end)
  producer 0  0       yes     0->0             0->0
  producer 1  1       yes     1->1             0->0
  consumer 0  2       yes     2->2             0->0
  consumer 1  3       yes     3->3             0->0
  node 0 queue: enqueued 100000, dequeued 100000
```

即使只有单节点，这个程序仍能证明三件事：

1. **所有权正确**：`enqueued == dequeued == 100000`，校验和等于 `0+1+…+99999`。
2. **绑核生效**：`cpu(start->end)` 相同，说明线程在整个运行期间没有迁移。
3. **代码路径完整**：跨节点路由的分支存在，只是在 `active_nodes == 1` 时退化成「都投给 0 号队列」。

`numa.h` 在 Linux 上的降级同样是显式的：`current_numa_node()` 返回 `-1`，`numa_node_count()` 返回 `1`。拿到 `-1` 的调用方应当打印「未知」，而不是把它当节点 0——这两件事在诊断时完全不同。

## 六、在 Linux 上验证真的跨了节点

Windows 上没有 `numastat`，多节点行为需要到 Linux / WSL2 上用真实节点观察。完整流程：

```bash
# 1. 看拓扑：几个节点、每个节点哪些 CPU
numactl --hardware
lscpu | grep -i numa

# 2. 把进程绑到节点 0，看它到底碰了多少远端内存
numastat -p $(pgrep -f numa_pipeline) | head

# 3. 看每个内存区域落在哪个节点（最直接的证据）
cat /proc/<pid>/numa_maps | head -20
```

`numastat -p` 的输出里，`local_node` 与 `other_node` 两列的比例就是答案：一个「按节点分片」的流水线，稳态下 `other_node` 应当只来自队列元数据和任务对象，而不是数据本身。如果 `other_node` 随时间线性增长，说明某处仍在跨节点访问数据——常见原因是消费者线程没有绑到对应节点，或者内存在生产者侧 first-touch 落到了错的节点。

更细一级：

```bash
perf mem record -a -g ./numa_pipeline      # 采样访存事件
perf mem report --sort=mem,symbol          # 看本地/远端命中比例
perf c2c record -a ./numa_pipeline         # 看缓存行在哪些核之间来回搬
```

本章示例本身不需要 `libnuma`，所以它在 Linux 上跑出来是「单节点降级」的结果。要做真实的多节点实验，把 `numa.h` 里的 `current_numa_node()` 换成 `numa_node_of_cpu(sched_getcpu())`，并在 CMake 里链接 `numa`。

## 七、我们踩过的两个坑

::: warning 坑一：join 错了对象
第一版把消费者和生产者放进同一个 `std::vector<std::thread>`，然后按「生产者编号」去 join。代码编译通过、偶尔也能跑完——因为 join 的其实是消费者线程，而消费者要等队列 `close()`，`close()` 又要等生产者 join，于是死锁。**线程句柄的编号和逻辑角色是两套坐标，混用不会报错，只会挂住。**
:::

::: warning 坑二：队列关闭后静默丢数据
`push` 在 `closed_` 为真时直接返回，不报错。本示例里关闭发生在生产者全部 join 之后，所以这条分支永远不会触发；但在真实系统里，如果关闭和环境下线是并发的，这条分支就会安静地吞掉消息。至少要把丢弃计数暴露出来。
:::

| 症状 | 原因 | 检查方法 |
| --- | --- | --- |
| `other_node` 持续增长 | 消费者没绑到对应节点，或内存在错误节点 first-touch | `numastat -p`、`numa_maps` |
| 吞吐上不去，CPU 却不忙 | 消费者被唤醒得太频繁，固定成本占比高 | 加大 `max_batch`，看 `residence` 的 p50 |
| 内存缓慢上涨 | 队列无界，或 `pop_batch` 之后仍持有引用 | 打印 `enqueued - dequeued` 与 `peak` |
| 单条消息延迟忽高忽低 | 批大小固定，但到达率波动 | 记录 `residence` 分布而不是均值 |
| 关停时挂住 | 消费者在等 `close()`，`close()` 在等生产者 | join 顺序：先生产者，再关闭，再消费者 |

## 小结

- 跨节点访问要么被显式化成一次消息投递，要么就隐式地摊在每一次访存上；流水线选前者。
- 每个节点一条有界队列，消费者只吃本地队列，是这套结构的最小正确形态。
- 批量的收益主要体现在**排队停留时间**，其次才是吞吐；批太大又会拉长单条延迟。
- `peak` 和 `residence` 是这条流水线的两个核心指标：一个有界队列如果没有顶到过上限，背压就没有真正发生。
- 单节点机器上要诚实降级：打印节点信息、保持代码路径完整，而不是假装做了远端实验。

下一页换个方向：不再追求吞吐，而是把 p99 压下去——[低延迟服务案例](./low-latency)。
