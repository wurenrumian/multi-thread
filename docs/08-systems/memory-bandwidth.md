---
title: 内存带宽与预取
description: 单核与全核带宽、内存通道与 NUMA 带宽、STREAM 类测试、读写不对称与非临时存储，以及区分带宽受限和延迟受限的方法。
---

# 内存带宽与预取

<span class="chapter-meta">08 / SYSTEMS · 约 18 分钟</span>

缓存页讲“命中哪一层”，这一页讲另一件事：**当数据必须从 DRAM 过一遍时，你被两个上限之一卡住——每秒能搬多少字节（带宽），或者一次能搬多快（延迟）。**

结论：单核几乎永远打不满内存带宽，因为一个核能同时挂起的未完成访存有限；反过来，一旦线程数上去了、带宽接近理论值的 60%–75%，再加线程只会让延迟变长。判断自己属于哪一种，只需要做一个实验：**加线程，看总带宽还涨不涨。**

## 1. 带宽从哪来：通道数 × 速率 × 位宽

理论峰值是一个乘法：

$$
\text{峰值带宽} = \text{传输速率(MT/s)} \times 8\ \text{B} \times \text{通道数}
$$

一条 64 位总线上每次传输 8 字节，所以 DDR5-4800 单通道就是 $4800 \times 8 = 38.4$ GB/s。

| 配置 | 理论峰值 | 实测可达（STREAM Triad，量级） |
| --- | --- | --- |
| DDR4-3200 双通道（桌面） | 51.2 GB/s | 35–42 GB/s |
| DDR5-4800 双通道（本机笔记本） | 76.8 GB/s | 40–50 GB/s |
| DDR5-5600 四通道（工作站） | 179 GB/s | 100–130 GB/s |
| DDR5-4800 八通道 ×2 socket（服务器） | 614 GB/s | 单节点 200–280 GB/s |

注意“实测可达”那一列：**通用 CPU 的 STREAM 很难超过理论值的 65%**，因为写操作要额外读一次（见第 4 节）、刷新与 ECC 有开销、内存控制器也有排队上限。所以判断“是否打满”的经验阈值是理论值的 60%–75%，而不是 95%。

## 2. 单核为什么打不满

一个核能同时挂起的缓存行填充请求是有限的：L1 的 miss 队列（line fill buffer）通常十几到二十几条，L2 的 miss 状态寄存器再多一些。用 Little 定律看：

$$
\text{带宽} = \frac{\text{在途字节数}}{\text{延迟}}
$$

本地 DRAM 延迟约 100 ns，如果一个核只有 32 条 64 B 的行在途，上限就是 $32 \times 64\ \text{B} / 100\ \text{ns} \approx 20$ GB/s。这正好是本机实测的单核水平——不是内存慢，是**单个核的并行度不够**。

要让带宽上去，只有三条路：

1. **更多核**：每个核各有一份在途额度，加核近似线性叠加，直到打满内存控制器。
2. **让预取器代劳**：硬件预取器在你的核之外维持流式请求，把有效在途数放大。这就是顺序访问比随机访问快几倍的第二个原因。
3. **提高单核的并行度**：一次读多个不相邻的位置（软件流水、展开循环、批处理），让多个 miss 同时在路上。

## 3. 可运行的带宽测试骨架

下面这段是 STREAM Triad 的最小实现：`a[i] = b[i] + 2 * c[i]`，每次迭代读 16 B、写 8 B。它自包含、在 Windows clang 与 Linux 上都能编译；三个数组各 256 MiB，总计 768 MiB，远大于 L3 与 TLB 覆盖，确保测的是 DRAM。

```cpp
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <new>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t kBytes = 256ull << 20;  // 每个数组 256 MiB

// 64 B 对齐：一条缓存行正好一个元素组，避免跨界访问污染测量。
struct Buffer {
    double* p;
    explicit Buffer(std::size_t count)
        : p(static_cast<double*>(::operator new(count * sizeof(double), std::align_val_t{64}))) {
        for (std::size_t i = 0; i < count; ++i) p[i] = 1.0;  // 先触碰页面，别把缺页算进计时
    }
    ~Buffer() { ::operator delete(p, std::align_val_t{64}); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
};

// STREAM Triad：a[i] = b[i] + 2 * c[i]，每次迭代读 16 B、写 8 B。
double triad(int threads, int reps) {
    const std::size_t n = kBytes / sizeof(double);
    Buffer a(n), b(n), c(n);
    const std::size_t chunk = n / static_cast<std::size_t>(threads);

    auto worker = [&](int id) {
        const std::size_t begin = chunk * static_cast<std::size_t>(id);
        const std::size_t end = (id == threads - 1) ? n : begin + chunk;
        double* pa = a.p;
        const double* pb = b.p;
        const double* pc = c.p;
        for (int r = 0; r < reps; ++r) {
            for (std::size_t i = begin; i < end; ++i) pa[i] = pb[i] + 2.0 * pc[i];
        }
    };

    const auto t0 = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> pool;
        pool.reserve(static_cast<std::size_t>(threads));
        for (int i = 0; i < threads; ++i) pool.emplace_back(worker, i);
    }  // 析构即 join
    const auto t1 = std::chrono::steady_clock::now();

    const double sec = std::chrono::duration<double>(t1 - t0).count();
    const double bytes = 3.0 * static_cast<double>(n) * sizeof(double) * reps;
    return bytes / sec / 1e9;  // GB/s（按“有效字节”，不含写分配产生的 RFO 流量）
}

}  // namespace

int main() {
    std::printf("%8s %12s\n", "threads", "GB/s");
    for (int t : {1, 2, 4, 8, 16, 20}) {
        std::printf("%8d %12.1f\n", t, triad(t, 4));
    }
}
```

在 i7-13650HX（20 线程、双通道 DDR5-4800、单 NUMA 节点）、`clang++ -std=c++23 -O2`、未绑核的条件下，连续三次运行里两次干净的结果：

```text
 threads         GB/s          threads         GB/s
       1         20.5                1         24.9
       2         28.8                2         32.0
       4         38.8                4         44.4
       8         42.8                8         42.1
      16         45.7               16         44.6
      20         43.3               20         41.1
```

第三次运行出现了 `4 线程 4.6 GB/s`、`20 线程 11.3 GB/s` 这样的数字——那一次机器上有别的进程在编译，CPU 被抢走了。**这不是程序的错，是测量的错**：带宽测试对“邻居”极其敏感，所以要么独占机器，要么至少取 5 次的中位数并把异常值写进报告。

曲线本身说明两件事：

- **单核 20–25 GB/s，约为理论峰值的 30%**，符合第 2 节的在途额度估算。
- **4–8 线程就到 42–46 GB/s，再加线程不涨反降**。从 4 线程往后就是**带宽受限**：更多的核只是在抢同一个内存控制器的队列，延迟变长，总带宽不变。

## 4. 读写不对称：写比读贵

上面的 Triad 里有个陷阱：写 `a[i]` 时，CPU 并不知道整条缓存行都会被覆盖，所以典型的做法是**先把这条行读进来（RFO, read-for-ownership），改完再写**。于是“写 8 B”实际产生了“读 64 B + 写 64 B”的流量。

这带来两个结果：

| 操作 | 实际 DRAM 流量 | 有效带宽 |
| --- | --- | --- |
| 只读扫描（sum） | 每 64 B 读一次 | 接近峰值 |
| 逐元素写（RFO） | 每 64 B 先读后写 | 约为只读的一半 |
| 非临时存储（NT store） | 每 64 B 只写一次 | 回到只读水平 |

**非临时存储（non-temporal store）** 就是绕开 RFO 的指令：`_mm256_stream_pd` / `_mm_stream_si128` 告诉硬件“这行我不会再读，直接写出去”。代价是写必须 32 B 对齐，并且要 `_mm_sfence()` 保证顺序。

把 Triad 的写换成 NT 存储，其余不变（同机、同 `-O2 -mavx2 -mfma`、同样的 256 MiB × 3）：

```text
 threads     普通 triad     NT triad
       1        19.6          30.8
       4        39.4          47.0
       8        44.0          50.4
      20        41.8          51.8
```

单核提升 57%，8 线程提升 15%，20 线程提升 24%——单核时省下的 RFO 流量立刻变成吞吐，核心数多了之后瓶颈转向内存控制器本身，省流量只换来小幅改善。这正是“先判断瓶颈层级，再选手段”的例子。

核心改动只有这几行（完整程序省略 `Buffer` 与线程部分，与上文相同；需要 `#include <immintrin.h>`，且只能在 x86-64 上编译）：

```cpp
// begin/end 先对齐到 4 个元素（32 B）：chunk = n / threads 不保证 begin 是
// 4 的倍数，而未对齐的 _mm256_load_pd 会直接访问违例（= crash，不是慢）。
const std::size_t ab = begin & ~std::size_t{3};
const std::size_t ae = end & ~std::size_t{3};
for (std::size_t i = ab; i + 4 <= ae; i += 4) {
    const __m256d vb = _mm256_load_pd(pb + i);
    const __m256d vc = _mm256_load_pd(pc + i);
    _mm256_stream_pd(pa + i, _mm256_fmadd_pd(vc, _mm256_set1_pd(2.0), vb));
}
_mm_sfence();  // 这一批写对其他核可见之后，再进下一轮
```

::: warning NT 存储不是万能加速
它绕过缓存，所以**写完之后马上要读的数据会被惩罚**（要重新从 DRAM 取）。只适合“写一次、长期不读”的场景：日志落盘、一次性初始化、流式转码输出。用它去写热点数据结构，性能会倒退。
:::

## 5. NUMA：带宽也要看“离谁近”

单节点机器上，所有核共享同一个内存控制器。多路服务器上，每个 socket 有自己的内存控制器，跨 socket 访问要过互联总线（UPI / Infinity Fabric）：

| 访问类型 | 延迟 | 带宽 |
| --- | --- | --- |
| 本地节点 | 80–120 ns | 该 socket 的全部通道 |
| 远程节点（跨 socket） | 本地 1.5–2 倍 | 受互联总线限制，通常只有本地的一半到三分之二 |
| 全机聚合 | — | 两个 socket 各自本地访问时近似线性叠加 |

所以“机器有 16 个通道”不等于“你的进程能用 16 个通道”。如果所有内存都落在节点 0、而线程跑在节点 1，你实际只能用互联总线那点带宽。分配策略见 [/06-numa/allocation](/06-numa/allocation)，测量手段见 [/06-numa/measurement](/06-numa/measurement)。

本机是单 NUMA 节点，这一节无法实测，只能给出量级——这也是本章反复强调“写清测量条件”的原因。

## 6. 带宽受限还是延迟受限

这两者的优化方向完全相反：带宽受限要“少搬字节”，延迟受限要“多挂请求”。

| 判据 | 带宽受限 | 延迟受限 |
| --- | --- | --- |
| 加线程后总吞吐 | 平台化甚至下降 | 近似线性上升 |
| 单线程 IPC | 不高，但稳定 | 很低，且随工作集增大而下降 |
| 每字节的 cycles | 接近硬件常数 | 远高于常数 |
| `perf stat` 特征 | LLC miss 数大，miss 率稳定 | LLC miss 率高，且 `dTLB` 也高 |
| 典型负载 | memcpy、向量加法、扫描聚合 | 链表、树、哈希点查、图遍历 |
| 优化手段 | 减少数据量、NT 存储、压缩、分块 | 预取、批处理、提高 MLP、改布局 |

一个快速自测：把线程数从 1 加到全核，如果总带宽只涨了 2 倍就停住（而不是接近核数），那基本是带宽或共享资源受限；如果涨到接近线性才停，说明你之前是延迟受限。

## 7. 怎么判断“已经打满带宽”

按证据强度排序：

1. **理论峰值对照**：实测稳定在理论值的 60%–75% 以上，基本可以认为接近上限。本机 76.8 GB/s 理论、46 GB/s 实测 = 60%，已是这类消费平台的正常上限。
2. **加核不涨**：4 线程与 20 线程的吞吐差小于 10%，说明瓶颈不在核数。
3. **uncore 计数器**：Linux 上 `perf stat -e uncore_imc_0/cas_count_read/,uncore_imc_0/cas_count_write/`（事件名随平台变化）能直接读到内存控制器的 CAS 计数，换算成字节数除以时间就是真实带宽。这是最硬的证据，但需要裸金属与对应 PMU 支持。
4. **对照实验**：把数据规模砍到能进 L3，如果吞吐暴涨 3 倍以上，说明原规模确实被 DRAM 卡住。

::: tip 别把“带宽打满”当结论，要当假设
“带宽打满了”是一个需要被证伪的假设。最常见的反例是：其实是某个核在自旋等锁，导致总吞吐上不去，看起来像带宽饱和。区分方法很简单——看每个核的利用率和 IPC 是否均匀；不均匀就不是带宽问题。
:::

## 8. 陷阱

- **首触页（first touch）污染测量**：第一次写会触发缺页，把分配时间算进带宽。先触碰一遍再计时。
- **编译器把循环优化掉**：结果没人用，整个循环会被删。要有一个可观测的 sink，或用 `volatile`/内联汇编屏障。
- **睿频与功耗墙**：笔记本上跑 20 线程的 AVX2 循环，频率会掉 20%–40%，带宽随之下降；这不是内存的问题。
- **P 核/E 核混跑**：本机 6 P + 8 E，20 个逻辑核里 E 核的单核带宽明显低；不绑核时线程落在哪颗核会让结果抖 30%。绑核方法见 [/07-affinity/windows](/07-affinity/windows)。
- **虚拟机**：云主机的“vCPU 数”与物理通道数没有对应关系，测出来的带宽是共享后的结果，不能用来推断硬件上限。

## 小结

1. 峰值带宽 = 速率 × 8 B × 通道数；通用 CPU 的实测上限通常是理论值的 60%–75%。
2. 单核受在途访存额度限制，约 20 GB/s 量级；加核到内存控制器饱和后就进入带宽受限区。
3. 写操作默认要 RFO，实际流量翻倍；NT 存储在“写一次不读”时能省掉这一半，但要 32 B 对齐并配 `sfence`。
4. 区分受限类型的方法只有一个：加线程看总吞吐是否还涨；带宽受限要少搬，延迟受限要多挂。
5. NUMA 让“带宽”变成“离谁近的带宽”，跨节点通常是本地的一半到三分之二。
