---
title: 性能工具箱
description: perf、VTune、Tracy、numastat、mpstat、pidstat、strace、bpftrace 与火焰图的分工，采样开销，以及一次从现象到证据的完整归因。
---

# 性能工具箱

<span class="chapter-meta">08 / SYSTEMS · 约 19 分钟</span>

工具不产生结论，只回答是非题：是不是锁竞争？是不是缓存缺失？是不是 IO 等待？所以选工具的标准不是“哪个高级”，而是**这个问题需要什么证据，哪个工具最便宜地给出它**。

结论：一套够用的组合只有五件——`mpstat`/`pidstat` 看资源分布，`perf stat` 看硬件计数，`perf record` + 火焰图看热点归属，`perf c2c`/VTune 看缓存与伪共享，`strace`/`bpftrace` 看系统调用与内核路径。其余工具都是这五件的特化。

## 1. 证据链：从现象到可复现的结论

```mermaid
flowchart LR
    A["现象<br/>QPS 降 / p99 抖 / CPU 满"] --> B["量化<br/>哪个指标变了？变了多少？"]
    B --> C["分层<br/>CPU / 缓存 / 带宽 / IO / 中断"]
    C --> D["采样<br/>perf record、bpftrace、WPA"]
    D --> E["归因<br/>热点函数？锁？系统调用？"]
    E --> F["对照实验<br/>改一个变量，复测"]
    F --> G{"指标回到预期？"}
    G -- "是" --> H["固化：加监控、写进复盘"]
    G -- "否" --> C
```

关键在“量化”与“对照”两步。跳过量化，你会优化一个并不存在的问题；跳过对照，你无法区分“改好了”和“这次跑得运气好”。

## 2. 工具矩阵

| 工具 | 平台 | 开销 | 回答什么问题 |
| --- | --- | --- | --- |
| `mpstat -P ALL 1` | Linux | 极低 | 每个核在干什么：`%usr`/`%sys`/`%soft`/`%irq`/`%iowait`/`%idle` |
| `pidstat -w -d -r -u 1` | Linux | 低 | 单进程的上下文切换、IO、缺页、CPU |
| `numastat -p <pid>` | Linux | 低 | 内存分布与跨节点访问比例 |
| `perf stat` | Linux 裸金属 | 低 | IPC、cache miss、TLB miss、分支预测失败 |
| `perf record/report` | Linux 裸金属 | 中（采样） | 热点函数与调用栈 |
| `perf c2c` | Linux 裸金属 | 高 | 哪条缓存行在被多核争抢（HITM） |
| `perf sched` | Linux | 中 | 调度延迟、迁移、唤醒链 |
| `strace -c` | Linux | 高（每次 syscall 都停） | 系统调用次数与耗时分布 |
| `bpftrace` | Linux 5.x+ | 低–中 | 任意内核/用户态事件计数与延迟直方图 |
| 火焰图 | Linux（perf 输出） | 离线 | 时间花在哪个调用栈 |
| VTune | Windows / Linux | 中 | 热点、内存访问、线程、微架构（TMA） |
| WPR / WPA | Windows | 低–中 | CPU 采样、DPC/ISR、磁盘/网络、ETW 事件 |
| Tracy | 跨平台 | 极低（插桩） | 帧时间、zone 耗时、线程时间线 |
| Process Explorer | Windows | 极低 | 线程级 CPU、句柄、栈（需符号） |

## 3. perf 四件套

**`perf stat`：先看有没有异常。**

```bash
perf stat -e cycles,instructions,cache-references,cache-misses,\
L1-dcache-load-misses,LLC-load-misses,dTLB-load-misses,branch-misses ./app
```

```text
     <cycles>        cycles
     <insns>         instructions              #  <IPC>  insn per cycle
     <refs>          cache-references
     <misses>        cache-misses              #  <pct>% of all cache refs
     <l1m>           L1-dcache-load-misses
     <llcm>          LLC-load-misses
     <dtlb>          dTLB-load-misses
     <bm>            branch-misses             #  <pct>% of all branches
```

三个数就够了：**IPC**（< 1 说明在等，> 2 说明并行度高）、**LLC miss 率**、**dTLB miss 率**。三者组合能直接指向章节：LLC 高 → [缓存](./cache)，TLB 高 → [大页](./tlb-hugepages)，都正常但吞吐不涨 → [带宽](./memory-bandwidth)。

**`perf record/report`：热点落在哪。**

```bash
perf record -F 999 -g --call-graph dwarf -p <pid> -- sleep 30
perf report --stdio --sort dso,symbol | head -40
```

`-F 999` 是采样频率（Hz），`-g` 采调用栈，`--call-graph dwarf` 用 DWARF 展开（比 frame pointer 准，但更贵）。

**`perf c2c`：谁在抢同一条缓存行。**

```bash
perf c2c record ./app
perf c2c report --stdio
```

看 `HITM` 列（hit modified）与 `LLC Miss` 列。HITM 非零且集中在某条地址上，基本可以确诊伪共享；具体哪两个变量共享，用 `perf c2c report` 的地址与符号列交叉看。

**`perf sched`：为什么线程没被及时调度。**

```bash
perf sched record -- sleep 10
perf sched latency          # 每个线程的最大/平均调度延迟
perf sched timehist         # 逐次唤醒、迁移、运行时长
```

## 4. 采样频率与开销

| 方式 | 典型频率 | 开销 | 失真来源 |
| --- | --- | --- | --- |
| 计数（`perf stat`） | 不采样，读寄存器 | 1%–3% | 多事件复用（multiplexing）导致估算 |
| 采样（`perf record -F 99`） | 99 Hz | 1%–5% | 采样偏差：短函数可能永远采不到 |
| 采样（`-F 999`） | 999 Hz | 3%–10% | 高频下 NMI 本身干扰缓存 |
| PEBS / LBR | 硬件缓冲 | 低于普通采样 | 需要特定 CPU 支持 |
| 插桩（Tracy zone） | 每事件 | 每 zone 几十纳秒 | 插桩点太多会改变热点分布 |
| `strace` | 每 syscall | 10×–100× | 完全改变时序，只能看次数不能看性能 |
| `bpftrace` | 每事件 | 低–中 | 探针过多会丢事件 |

::: warning 采样会改变被观察对象
`perf record -F 999 -g --call-graph dwarf` 在高频交易或超低延迟服务上可能让 p99 翻倍。做尾延迟分析时，先用 99 Hz 甚至 49 Hz，确认方向后再提高频率。
:::

## 5. 火焰图：怎么生成、怎么读

```bash
perf record -F 999 -g -p <pid> -- sleep 30
perf script > out.perf
stackcollapse-perf.pl out.perf > out.folded
flamegraph.pl --title "app on 30s" out.folded > flame.svg
```

三条读法，按重要性排序：

1. **宽度 = 占比，不是耗时。** 一根很宽的 `memcpy` 意味着 30% 的采样落在它上面，不是“它花了 30 秒”。
2. **看“平顶”。** 一个函数自己很宽、下面没有子调用，说明它自己就是热点（自耗时）。有子调用的宽条要往下追到叶子。
3. **不要用“栈的深度”当调用深度解读。** 火焰图上的上下关系是调用者/被调用者，不是时间顺序。

常见误读：把 `[unknown]` 当成“没有热点”。那通常是符号缺失或栈被内联打断，先装 debug 包、改用 `--call-graph fp` 或编译时保留 frame pointer。

对于**阻塞型**瓶颈（等锁、等 IO），on-CPU 火焰图看不到任何东西——线程在睡觉。这时需要 **off-CPU 火焰图**：`bpftrace` 的 `offcputime` 或 `perf sched` + 自定义折叠，才能看到“时间花在等什么上”。

## 6. Windows 侧：VTune、WPA、Tracy

| 需求 | 工具 | 命令 / 操作 |
| --- | --- | --- |
| 热点函数 | VTune Hotspots | `vtune -collect hotspots -result-dir r1 ./app.exe` |
| 缓存与内存 | VTune Memory Access | `vtune -collect memory-access ./app.exe` |
| 线程与锁 | VTune Threading | `vtune -collect threading ./app.exe` |
| 微架构瓶颈 | VTune Microarchitecture (TMA) | `vtune -collect uarch-exploration ./app.exe` |
| 系统级 CPU/DPC/ISR | WPR + WPA | `wpr -start CPU -filemode`，复现后 `wpr -stop trace.etl` |
| 帧级时间线 | Tracy | 代码里插 `ZoneScoped`，连 Tracy 客户端查看 |

VTune 需要程序带符号（`-g` 或 PDB）。MinGW/clang64 构建的程序符号可能不完整，建议同一份代码用 clang-cl + PDB 复现一次再分析。WPA 的强项不是热点，而是**系统视角**：哪个进程在等 IO、哪个核在处理 DPC、每次上下文切换发生在哪。

Tracy 的开销极低（未连接的宏展开为空），适合长时间运行的服务；它给的是“每帧/每任务耗时”，不是硬件计数器。两者互补：Tracy 定位到“哪个阶段慢”，VTune 解释“为什么慢”。

## 7. 一行命令清单

| 目的 | 命令 |
| --- | --- |
| 每核在干什么 | `mpstat -P ALL 1` |
| 单进程切换与缺页 | `pidstat -w -r -u -p <pid> 1` |
| 内存落在哪个节点 | `numastat -p <pid>` / `numastat -m` |
| 系统调用次数 | `strace -c -f -p <pid>` |
| 哪个文件在被反复打开 | `strace -e trace=openat -f ./app` |
| 每次调度的运行时长分布 | `bpftrace -e 'tracepoint:sched:sched_switch { if (@ts[tid]) { @us[comm] = hist((nsecs - @ts[tid]) / 1000); } @ts[tid] = nsecs; }'`（`if` 是必要的，第一次切换时 `@ts[tid]` 还不存在） |
| 谁在等锁 | `bpftrace -e 'kprobe:futex_wait { @[ustack] = count(); }'`（需符号） |
| 内核栈采样 | `perf record -e cpu-clock -g -a -- sleep 5` |
| IO 每次传输多慢 | `iostat -x 1` 的 `await`、`aqu-sz` |
| 网卡是否丢包 | `ethtool -S eth0 | grep -i drop` |

## 8. 一次完整的归因：QPS 下降 40%

下面是这类问题的标准走向。**所有数字都是量级示例**，用来演示证据的形状，不是某台机器的实测值；你要在自己的环境里复现每一步。

**现象**：服务 QPS 从 12000 掉到 7000，CPU 利用率从 60% 涨到 85%，p99 从 8 ms 涨到 40 ms。没有发布新版本。

| 步 | 命令 | 看到什么 | 排除/确认 |
| --- | --- | --- | --- |
| 1 | `mpstat -P ALL 1` | 所有核 `%usr` 都高，`%sys` 从 8% 涨到 25%，`%iowait` 接近 0 | 排除 IO 与中断（无 `%soft` 尖峰） |
| 2 | `pidstat -w -p <pid> 1` | `cswch/s` 从 2 万涨到 30 万，`nvcswch/s`（非自愿）也上升 | 大量阻塞式上下文切换，指向锁或等待 |
| 3 | `perf stat -p <pid> -- sleep 10` | IPC 从 1.4 掉到 0.7，LLC miss 率基本不变 | 不是缓存问题，是在等（自旋或睡眠） |
| 4 | `perf record -F 999 -g -p <pid> -- sleep 30` + 火焰图 | `std::mutex::lock` 占比 35%，其下是 `write_log` | 锁定到日志路径 |
| 5 | `perf sched latency` | 最大调度延迟从 0.4 ms 涨到 6 ms，集中在几个线程 | 与日志锁的等待时间吻合 |
| 6 | `bpftrace` 统计 futex 等待 | 90% 的 futex 等待来自 `write_log` 的同一把锁 | 确诊：日志锁竞争 |
| 7 | 对照实验 | 把日志改成每线程独立缓冲 + 后台刷盘，其余不变 | `cswch/s` 回落到 3 万，QPS 回到 11500 |

为什么必须走完第 4–6 步：`cswch/s` 高只能说明“有等待”，不能说明“等什么”。很多团队在这里就下结论“锁太多”，然后把所有锁换掉，结果只是把竞争挪到了别处。**火焰图给归属，futex/bpftrace 给确认，对照实验给因果。**

如果第 2 步看到的是 `nvcswch/s`（非自愿切换）暴涨而不是 `cswch/s`，方向就完全不同：那是线程数超过核数、被时间片抢占，解法是减线程或绑核（见 [/07-affinity/linux](/07-affinity/linux)），与锁无关。

## 9. 测量脚手架

写自己的微基准时，一个能自动打印耗时的 RAII 计时器就够用。它比手写 `clock()` 差在只有单次测量，但胜在不会忘记停止。

```cpp
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>

namespace {

// 只测“这段代码的墙钟时间”，不做统计分析；真正的基准要重复多次取分位数。
class ScopedTimer {
public:
    explicit ScopedTimer(const char* label)
        : label_(label), t0_(std::chrono::steady_clock::now()) {}
    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;
    ~ScopedTimer() {
        const auto dt = std::chrono::steady_clock::now() - t0_;
        const double us = std::chrono::duration<double, std::micro>(dt).count();
        std::printf("[%-24s] %10.2f us\n", label_, us);
    }

private:
    const char* label_;
    std::chrono::steady_clock::time_point t0_;
};

void touch_pages(char* p, std::size_t bytes, std::size_t page) {
    for (std::size_t off = 0; off < bytes; off += page) p[off] = 1;
}

}  // namespace

int main() {
    constexpr std::size_t kBytes = 64ull << 20;
    // 注意用 make_unique_for_overwrite：make_unique<char[]>(n) 会值初始化
    // （清零）整块内存，缺页就发生在计时开始之前，第一遍也就测不出缺页了。
    auto buf = std::make_unique_for_overwrite<char[]>(kBytes);
    {
        ScopedTimer t{"first touch 64 MiB"};
        touch_pages(buf.get(), kBytes, 4096);
    }
    {
        ScopedTimer t{"second pass 64 MiB"};
        touch_pages(buf.get(), kBytes, 4096);
    }
}
```

它输出的两行会差一个数量级（本机量级：十几毫秒对几百微秒）：第一遍包含 16384 次缺页，第二遍全是命中。**这个差值本身就是证据**——如果你在测别的操作时看到类似形状，说明测量被缺页污染了。反过来，如果你的第一遍几乎没有变慢，先确认内存是不是在计时开始前就已经被写过（构造时清零、`resize`、上一次使用留下的痕迹），而不是急着下“缺页很便宜”的结论。

## 10. 采集纪律

- **一次只改一个变量。** 同时改绑核、线程数和日志级别，之后无法归因。
- **先记录基线。** 优化前跑三次，记 p50/p99 与关键计数器，否则“变快了”只是感觉。
- **保存原始数据。** `perf.data`、`.etl`、火焰图 SVG 都留下，复盘时还要用。
- **采样工具不要在生产常态开启。** 尤其是 `strace` 和 `-F 999` 的 `perf record`；用 `bpftrace` 做低开销的长期计数。
- **区分“平均值变好”和“尾延迟变好”。** 大多数线上事故是 p99，不是均值。
- **在共享机器上测性能等于没测。** 本章的带宽实验已经演示过：邻居一编译，数字就崩。

## 小结

1. 工具只回答是非题；先量化现象，再选工具，最后一定要做对照实验。
2. 五件套覆盖八成场景：`mpstat`/`pidstat` 看分布，`perf stat` 看计数，`perf record`+火焰图看归属，`perf c2c` 看争抢，`strace`/`bpftrace` 看路径。
3. 火焰图宽度是占比不是耗时；阻塞型瓶颈要 off-CPU 火焰图，on-CPU 图上看不到。
4. 采样有开销也有偏差：99 Hz 起步，确认方向再提高；`strace` 只能看次数，不能看性能。
5. Windows 上用 VTune 看微架构、WPA 看系统视角、Tracy 看帧级时间线，三者互补而非替代。
