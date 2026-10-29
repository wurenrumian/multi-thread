---
title: 缓存层次与一致性
description: L1/L2/L3 的容量与延迟、64 字节缓存行、MESI/MESIF、store buffer 与预取器，以及用 perf 或 VTune 读出缓存缺失。
---

# 缓存层次与一致性

<span class="chapter-meta">08 / SYSTEMS · 约 16 分钟</span>

缓存这一层只有一个核心事实：**CPU 想拿数据时，数据在哪一层，决定了它等多久**。L1 命中只要几个周期，本地 DRAM 要八十到一百多纳秒，中间差了五十倍；而同样一次 DRAM 访问，如果访问模式可预测，硬件能提前把它搬进来，实际等待可能只剩三分之一。

所以“缓存友好”不是一句风格建议，它由三件具体的事决定：工作集大小、访问步长（是否连续）、以及是否与其他核共享同一条缓存行。

## 1. 为什么是三层

SRAM 越快越贵越小，这是物理约束，不是设计选择。厂商能做的只是在这个约束下多切几刀：L1 保延迟，L2 保命中率，L3 保跨核共享与最后一道拦截。

| 层级 | 本机量级（i7-13650HX） | 典型延迟 | 私有/共享 | 组织方式 |
| --- | --- | --- | --- | --- |
| L1d | 48 KB / P 核，32 KB / E 核 | 4–5 周期（1–2 ns） | 每核私有 | 12 路组相联，64 B 行 |
| L1i | 32–64 KB | 4–5 周期 | 每核私有 | 指令缓存，与 L1d 分开 |
| L2 | 2 MB / P 核；E 核按 4 核一簇共享 | 12–20 周期 | 每核私有 | 10–16 路组相联，64 B 行 |
| L3 | 24 MB | 40–70 周期（15–25 ns） | 全核共享，按片切分 | 多片互联，每片独立组相联 |
| DRAM | 取决于插条 | 80–120 ns | 全机 | 双通道 DDR5 |

两个工程含义：

**L2 的“私有”是硬边界。** 一个线程的数据被另一个线程读过，这份数据就多了一份副本，一致性协议要负责让它们不打架——这份开销在后文。

**L3 是共享的，也是争抢点。** 多核同时跑大工作集时，L3 命中率会随核数上升而下降，不只是因为容量被分掉，还因为替换策略在多流访问下变差。这解释了为什么“单线程跑得飞快”的代码，上到 16 线程后每线程吞吐只有原来的三分之一。

## 2. 一条缓存行：地址是怎么切的

x86-64 的物理地址被切成三段：标签（tag）、组索引（set index）、块内偏移（offset）。以 64 B 行、8 路组相联、256 组（16 KB）为例：

```text
 47                        12 11         6 5        0
+---------------------------+-------------+----------+
|          tag (36 bit)     | set (8 bit) | off (6b) |
+---------------------------+-------------+----------+
                              |             |
                              |             +-- 行内偏移，64 B 内任选一字节
                              +---------------- 选中一个组，组内 8 路并行比较 tag
```

三个可以直接用的推论：

1. **步长 64 B 是分水岭。** 步长 ≤ 64 B 时，每 64 B 才需要一次新行填充；步长再大，就可能每步一次 miss。
2. **组冲突与容量无关。** 两个相隔 16 KB × 8 = 128 KB 的地址会映射到同一组；若同时访问 9 个这样的地址，即使总量只有几 KB，也会互相踢出。这就是“数组大小刚好是 2 的幂”时偶发变慢的原因之一。
3. **相邻变量可能共享一行。** 这是伪共享的硬件根源：两个核写同一条行里的不同变量，硬件看到的是“同一条行被写”，于是反复作废。

## 3. 多核之间：MESI 与 MESIF

每个缓存行都带一个状态位。Intel 用 MESIF（多一个 Forward），AMD 用 MOESI（多一个 Owned），语义大同小异，这里以 MESI 为主、标出 F 的位置。

| 状态 | 含义 | 是否脏 | 其他核能否直接读 | 谁来响应读请求 |
| --- | --- | --- | --- | --- |
| M（Modified） | 只有我有，且已修改 | 是 | 否，必须先回写或转发 | 本核 |
| E（Exclusive） | 只有我有，与内存一致 | 否 | 可以，静默降级为 S | 内存 |
| S（Shared） | 多核都有，干净 | 否 | 是 | 内存（MESIF 下由 F 核转发） |
| F（Forward） | 多核都有，但指定一个核负责转发 | 否 | 是 | F 核，省一次内存访问 |
| I（Invalid） | 无效或不在缓存 | — | 否 | — |

```mermaid
stateDiagram-v2
    [*] --> I
    I --> E: 本核读，无其他副本
    I --> S: 本核读，他核有干净副本
    I --> M: 本核写（读后写或写分配）
    E --> M: 本核写，无需通知任何人
    S --> M: 本核写，先广播 invalidate 并等待确认
    M --> S: 他核读，回写并降级
    M --> I: 他核写，回写后作废
    S --> I: 他核写，收到 invalidate
```

真正贵的是 `S → M` 这条边：写一个被两个核共享的行，必须先让另一个核作废。**这一次往返不是一个内存访问，而是一次核间通信**，量级在几十到几百纳秒，取决于两个核是否在同一个 L3 片上。如果两个线程在紧循环里各写一次同一条行，这条边会被反复走，吞吐可能掉到单线程的十分之一——这就是伪共享为什么比“多一次内存访问”严重得多。

## 4. store buffer 与 invalidate queue：为什么需要内存序

MESI 描述的是稳态，不是时序。为了让写不阻塞流水线，每个核都有一个 store buffer：写指令退休后先进缓冲区，稍后才真正进入缓存并对外可见。同样，收到的 invalidate 消息也先进 invalidate queue，稍后才处理。

这带来两个“看不见的重排”：

- 本核先写 A 再写 B，其他核可能先看到 B。写还在 store buffer 里排队。
- 本核先读 A 再读 B，其他核看来顺序可能相反。invalidate 还在队列里没处理完。

这不是 bug，是性能必需的设计。C++ 内存模型里的 `memory_order_release/acquire`、`atomic_thread_fence`，本质上就是告诉编译器与 CPU“在这条线上把 store buffer 刷掉 / 把 invalidate queue 排空”。具体语义与代码写法属于 [/03-memory-model/memory-order](/03-memory-model/memory-order)，这里只需要记住一句：

> 缓存一致性保证的是“最终每个地址只有一个值”，不保证“多个地址的写入顺序”。顺序要自己买。

## 5. 预取器：它擅长什么，不擅长什么

现代 CPU 里有好几组硬件预取器，各自盯不同的模式：

| 预取器 | 盯什么 | 有效场景 | 失效场景 |
| --- | --- | --- | --- |
| L1 步长预取器 | 固定步长的地址序列（通常几条流） | 数组遍历、列主序扫描 | 步长随机、多流交错超过跟踪数 |
| L2 流式预取器 | 连续页内的顺序访问 | memcpy、逐行解析 | 每次跳页 |
| 相邻行预取 | 命中一行时顺手取下一行 | 顺序代码、指令流 | 稀疏访问（白烧带宽） |
| 软件预取 | `__builtin_prefetch(p + k)` / `_mm_prefetch` | 指针追逐、哈希桶、树遍历 | 距离估错，反而挤掉有用数据 |

三条经验：

1. **预取器不跨越 4 KB 页边界做盲目推测。** 它不知道下一页映射到哪，所以步长接近页大小的访问会周期性断档。
2. **依赖链会杀死一切预取。** 链表、树、哈希冲突链的下一步地址要等上一步的结果，硬件无法提前。这是“顺序数组比链表快十倍”的真正原因，不是“链表多一次指针解引用”这么轻。
3. **软件预取要提前约一个内存延迟的距离**，在 3 GHz 上大约 200–400 条指令，相当于把循环展开 8–16 次后提前预取。提前太少没用，太多会污染缓存。

## 6. 最小示例：用步长把三层缓存走一遍

下面这段代码不需要任何平台 API，在 Windows clang 与 Linux 上都能编译。它用不同步长遍历同一块 64 MiB 内存（远大于本机 24 MB L3），输出“每次访问平均多少纳秒”。

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr std::size_t kTotalBytes = 64ull << 20;  // 64 MiB，远大于本机 24 MiB L3

// 按固定字节步长遍历同一块内存，返回“每次访问”的平均时间（纳秒）。
double walk(std::size_t stride_bytes) {
    const std::size_t count = kTotalBytes / sizeof(std::uint64_t);
    std::vector<std::uint64_t> v(count, 1);
    const std::size_t step = stride_bytes / sizeof(std::uint64_t);
    if (step == 0 || step > count) return 0.0;

    std::uint64_t sink = 0;
    std::size_t visits = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int lap = 0; lap < 8; ++lap) {
        for (std::size_t i = 0; i < count; i += step) {
            sink += v[i];
            ++visits;
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    if (sink == 0xdeadbeefull) std::puts("sink");  // 让 sink 变成可观测用途，循环不会被整个删掉
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    return ns / static_cast<double>(visits);
}

}  // namespace

int main() {
    std::printf("%8s %14s\n", "stride", "ns/access");
    for (std::size_t s : {8ull, 16ull, 32ull, 64ull, 128ull, 256ull, 512ull, 4096ull}) {
        std::printf("%6zu B %12.2f\n", s, walk(s));
    }
}
```

在 i7-13650HX（20 线程、24 MB L3、单 NUMA 节点）、`clang++ -std=c++23 -O2`、未绑核、机器上还有其他进程的条件下，两次运行的输出如下（左列第一次，右列第二次）：

```text
  stride     ns/access          stride     ns/access
     8 B         0.57              8 B         1.07
    16 B         0.88             16 B         1.05
    32 B         1.70             32 B         1.70
    64 B         2.87             64 B         2.94
   128 B         4.40            128 B         5.31
   256 B         4.98            256 B         5.70
   512 B         4.79            512 B         5.78
  4096 B        12.86           4096 B        14.57
```

两次的绝对值差了将近一倍（8 B 那一行 0.57 与 1.07），但**曲线的形状完全一致**：这才是可以拿来下结论的东西。

怎么读这条曲线：

- **8 B 一行一个元素**：顺序流，预取器全速工作，每次访问不到 1 纳秒——这一行的抖动主要来自频率波动，不是缓存行为。
- **64 B 之后近似翻倍**：步长跨过一条缓存行后，每步都要一条新行，于是 64 B→128 B 翻倍（2.87→4.40）；再往上每次仍然只取一条行，却只用到其中一小段，所以增长放缓。
- **256 B 到 512 B 反而持平**：瓶颈已经从“取行”变成“DRAM 延迟”，一条行里用 8 B 还是 16 B，对总时间影响很小。
- **4096 B 明显抬头**：每一步都落在新的 4 KB 页上，TLB 压力开始出现（下一页会量化它）。

::: warning 这些数字不能直接当结论
差异来自笔记本的睿频、后台进程、P 核/E 核调度。**任何缓存相关的结论，至少要重复 5 次、看中位数，并且绑核。** 完整的基准纪律属于第 09 章的《基准测试方法论》。
:::

## 7. 容量与带宽：两个不同的瓶颈

初学者常把“缓存不够大”和“内存不够快”混为一谈。它们对应完全不同的优化手段。

| 症状 | 本质 | 判断方法 | 优化方向 |
| --- | --- | --- | --- |
| 工作集刚好超出 L3，命中率断崖 | 容量 | 逐渐增大数据规模，画 miss 率 vs 大小的曲线 | 分块（blocking）、压缩数据、改变布局 |
| 数据放得下但吞吐上不去 | 带宽 | 线程数增加后吞吐平台化，miss 率不高 | 减少总流量（少读一遍、用位宽更小的类型）、NT 存储 |
| 单线程远慢于预期 | 延迟 | 指针追逐测出的 ns/hop 接近 DRAM 延迟 | 提高 MLP（同时挂多个未完成访问）、预取 |
| 多线程互相拖慢 | 一致性流量 | `perf c2c` 看到大量 HITM | 消除伪共享、减少共享写 |

**容量问题用“分块”解决**：把大矩阵乘法切成能装进 L2 的小块，让每块数据在被换出前用尽。**带宽问题只能靠“少搬”**：任何缓存都救不了“必须把 1 GB 数据读一遍”的负载。

## 8. 测量：读到 cache miss 的数字

在 Linux（裸金属，PMU 可用）上，`perf stat` 是最快的入口：

```bash
perf stat -e cycles,instructions,L1-dcache-loads,L1-dcache-load-misses,LLC-loads,LLC-load-misses ./stride
```

输出形态如下（尖括号是字段位置，不是数值）：

```text
     <cycles>      cycles
     <insns>       instructions              #  <IPC>  insn per cycle
     <l1loads>     L1-dcache-loads
     <l1misses>    L1-dcache-load-misses     #  <pct>% of all L1-dcache accesses
     <llcloads>    LLC-loads
     <llcmisses>   LLC-load-misses           #  <pct>% of all LL-cache accesses
```

读法：

- **IPC < 1 且 L1 miss 率高**：访存受限，先看访问模式（步长、随机性、共享）。
- **L1 miss 率低但 LLC miss 高**：数据能进 L2 却装不进 L3，考虑分块或缩小工作集。
- **LLC miss 数很大但 IPC 正常**：可能在流式扫描，硬件预取已经吃掉了延迟，不必优化。
- **`perf stat` 报 `<not supported>`**：多半在虚拟机里（含 WSL2），换裸金属。

想要“哪条缓存行在被抢”，用 `perf c2c record ./app` 再 `perf c2c report`，看 HITM（hit modified）列；这一列非零基本就是伪共享的确诊。完整命令与火焰图配合见[工具箱](./toolbox)。

Windows 上没有 `perf`。对应的做法是 VTune 的 **Memory Access** 分析（`vtune -collect memory-access ./app.exe`），它给出每个函数/代码行的 L1/L2/L3 命中与 DRAM 流量；或者用 Intel PCM 读 uncore 计数器。WPA 的 CPU 采样只给调用栈和 DPC/ISR，不给缓存缺失计数，别在 WPA 里找。

## 9. 与 03 章的分工

同一条缓存行，两章各看一半，不要互相重复：

| 问题 | 在哪一章 |
| --- | --- |
| 为什么两个核写同一条行会慢？MESI 怎么抖？store buffer 为什么存在？ | 本章 |
| 代码里怎么发现它？`alignas(64)` 怎么加？`hardware_destructive_interference_size` 用不用？ | [/03-memory-model/false-sharing](/03-memory-model/false-sharing) |
| 原子操作和 fence 为什么能阻止重排？ | [/03-memory-model/memory-order](/03-memory-model/memory-order) |
| 怎么用 `perf c2c` 证明是伪共享而不是别的？ | 本章第 8 节 |

一句话总结分工：**本章解释“硬件为什么抖”，03 章解释“代码怎么改”。**

## 10. 陷阱与边界

- **`std::hardware_destructive_interference_size` 不是 64 的保证。** 它只是编译器给的建议值，跨编译器/跨 ABI 可能不同，不要用它做序列化布局。
- **补齐（padding）会放大内存占用。** 每个计数器补到 64 B，100 万个计数器就是 64 MB，可能把原本能进 L3 的结构顶出去。要按“写频率”决定补哪些。
- **`alignas(64)` 只保证起始地址对齐，不保证不共享。** 一个 60 B 的结构体后面再放一个 8 B 字段，仍然会同行。
- **共享读是便宜的，共享写才贵。** 只读的配置表被 20 个核读，会稳定在 S/F 状态，几乎无成本；一旦有一个核定期写它，整张表都会反复失效。
- **不要在大页/非临时存储之前先上缓存优化。** 先证明瓶颈在缓存层（第 8 节的证据），再动手。

## 小结

1. 缓存层用“数据在哪”决定延迟：L1 几周期、L3 几十周期、DRAM 约 100 ns，相邻层差 4–5 倍。
2. 64 B 缓存行 + 组相联，决定了步长和地址对齐会显著影响命中率；容量问题靠分块，带宽问题只能靠少搬。
3. MESI/MESIF 保证单一写者，但 `S → M` 需要核间往返；store buffer 与 invalidate queue 让“顺序”必须显式购买。
4. 预取器只帮你可预测的访问；依赖链（链表、树、哈希冲突链）永远等真延迟。
5. 证据优先：`perf stat` 看 miss 率，`perf c2c` 看 HITM，VTune 看 Windows。
