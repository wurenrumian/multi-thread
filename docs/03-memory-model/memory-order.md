---
title: memory_order 六种语义
description: 六种 memory_order 各保证什么、允许哪些重排、代价落在哪，附决策树与 x86 反汇编实测。
---

# memory_order 六种语义

<span class="chapter-meta">03 / MEMORY MODEL · 约 16 分钟</span>

结论先行：`memory_order` 是给编译器和硬件的“重排许可范围”，不是给读者的注释。选序的正确姿势是先用 `seq_cst` 把程序写对，再用测量证明某处放松有收益，最后用一条 hb 论证说明放松后为什么仍然正确。跳过前两步直接填 `relaxed`，等于把正确性交给运气；只填 `seq_cst` 而不测量，则可能在一段热路径上白付屏障的代价。

## 一张表说清六种序

先建立强度阶梯：`relaxed` < `acquire` / `release` < `acq_rel` < `seq_cst`。`consume` 不在阶梯上——它从未被主流编译器真正实现，标准允许实现按 `acquire` 处理，实践中应避免使用。

| 序 | 作为读 | 作为写 | 允许的重排 | 需要配对 | 典型用途 | 代价量级 |
| --- | --- | --- | --- | --- | --- | --- |
| `relaxed` | 原子读 | 原子写 | 与任何其他操作重排（仅受同线程 sequenced-before 约束） | 不需要 | 计数器、统计、序号分配 | 单次读写在 x86 上就是普通 `mov`；RMW 仍是 `lock` 前缀 |
| `consume` | 依赖序 | 不可用 | 只约束数据依赖链 | 名义上配 release | 无（已不推荐） | 实现上等同 acquire |
| `acquire` | 原子读，后续读写不能上移 | 不可用 | 之前的操作不能移到它后面 | 必须是读到 release 写的值 | 消费发布的数据、加锁 | x86 上与 `mov` 相同；ARM 上是 `ldar` |
| `release` | 不可用 | 原子写，之前的读写不能下移 | 之后的操作不能移到它前面 | 必须被 acquire 读到 | 发布数据、解锁 | x86 上与 `mov` 相同；ARM 上是 `stlr` |
| `acq_rel` | 兼有 | 兼有 | 两侧都不能穿越 | 用于 RMW | CAS 循环、自旋锁的 `exchange` | x86 上 RMW 本就是全屏障 |
| `seq_cst` | 原子读 + 全序 | 原子写 + 全序 | 所有 `seq_cst` 操作之间存在单一全序，且 store-load 不能重排 | 不需要显式配对 | 默认选择、Dekker 类算法 | x86 的 store 变成 `xchg` 或加 `mfence`；RMW 与 relaxed 相同 |

表里“允许的重排”一行最容易被误读：它说的是**这条操作**对周围操作的约束，而不是“编译器一定会重排”。`acquire` 不禁止两条普通读之间交换，`release` 不禁止两条普通写之间交换——它们只管住“跨越这条原子操作”的方向。

## relaxed：原子但不排序

`relaxed` 常被误解成“没有保证”。它其实保证了四件事：

1. 这条操作本身不可分割，不会读到半个值。
2. 对同一个原子变量，所有线程看到同一个修改顺序（modification order），不会出现“先看到新值再看到旧值”。
3. RMW 类操作（`fetch_add`、`exchange`、CAS）总是读到修改顺序里最新的值。
4. 同一线程内，sequenced-before 的操作不会被这条原子操作破坏。

它**不**保证的是“跨变量的顺序”。所以 `relaxed` 的合法用途是那些“值本身就是全部信息”的场景：

```cpp
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

std::atomic<long> g_requests{0};
std::atomic<long> g_errors{0};

void worker(int iters) {
    for (int i = 0; i < iters; ++i) {
        // 只是计数：没有别的数据要靠它发布，用 relaxed 足够。
        g_requests.fetch_add(1, std::memory_order_relaxed);
        if (i % 1000 == 0) {
            g_errors.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

int main() {
    constexpr int kIters = 200000;
    std::vector<std::thread> pool;
    for (int i = 0; i < 4; ++i) pool.emplace_back(worker, kIters);
    for (auto& t : pool) t.join();
    std::printf("requests=%ld errors=%ld\n",
                g_requests.load(std::memory_order_relaxed),
                g_errors.load(std::memory_order_relaxed));
}
```

反过来，用 `relaxed` 传递“数据 + 标志”就是错的：

```cpp
#include <atomic>

std::atomic<int> g_data{0};
std::atomic<bool> g_ready{false};

void publish_broken() {
    // ✗ 两个 relaxed 之间没有顺序：读者可能先看到 ready，再看到旧的 data
    g_data.store(42, std::memory_order_relaxed);
    g_ready.store(true, std::memory_order_relaxed);
}

void publish_fixed() {
    g_data.store(42, std::memory_order_relaxed);   // data 本身仍是 relaxed，但它被 release 保护
    // ✓ release：保证 data 的写在 ready 之前对其他核可见
    g_ready.store(true, std::memory_order_release);
}
```

注意第二段的写法：被发布的数据**不需要**自己带序，只要发布点用 `release`，它之前的写就都被“挡”在发布之前。这是选序时最省力的经验：**序加在交接点上，不加在数据上**。

## seq_cst：唯一给出全序的选项

`seq_cst` 除了包含 `acq_rel` 的全部约束，还额外规定：所有 `seq_cst` 操作（读和写都算）可以被排进一个全局顺序 S，且 S 与每个线程的程序序一致。这条额外约束专门用来排除“两个线程各看到对方没写”的悖论。

用 [导读页](./index) 里那个 store buffering 实验可以直观看到差别：把两个 `seq_cst` 都换成 `relaxed`，`(r1, r2) == (0, 0)` 就变得可能；换成 `acquire`/`release`（写 release、读 acquire）**仍然**可能——因为 release/acquire 不阻止“我的读越过我的写”。只有全序能排除它。

`seq_cst` 的代价主要落在**写**上。在 x86-64 上实测反汇编（clang 22.1.3，`-O2`，Intel 语法）：

```bash
clang++ -std=c++23 -O2 -S -masm=intel barrier.cpp -o barrier.s
```

```text
# 同一份源码里的几个函数，只保留关键指令
seq_store:
    mov     eax, 1
    xchg    dword ptr [rip + a], eax      # seq_cst 写：xchg 隐含 lock，全屏障
rel_store:
    mov     dword ptr [rip + a], 1        # release 写：普通 mov
acq_load:                                 # acquire 读：普通 mov
rlx_load:                                 # relaxed 读：普通 mov
seq_fence:
    lock    or dword ptr [rsp], 0         # seq_cst fence
rel_fence:
    #MEMBARRIER                            # release fence 在 x86 上为空
rlx_add:
    lock    inc dword ptr [rip + a]       # RMW 天然带 lock
seq_add:
    lock    inc dword ptr [rip + a]       # 与 relaxed 完全相同
```

这张输出能解释三件常见困惑：

- **x86 上 acquire 读、release 写是免费的**，和 relaxed 编译出同一条 `mov`。所以“我把 acquire 改成 relaxed 提速”在 x86 上通常什么也得不到，却丢掉了正确性。
- **x86 上 seq_cst 的 RMW 不比 relaxed 贵**，因为 `lock` 前缀本身就是全屏障。你的放松在这里没有收益。
- **真正有差价的是 seq_cst 的纯写**：`xchg` 隐含 lock，一次原子交换本身就要几十个周期；缓存行不在本核时还要再加一次核间传递的代价。

ARM64 的形状完全不同：`relaxed` 是 `ldr`/`str`，`acquire` 是 `ldar`，`release` 是 `stlr`，`seq_cst` 常需额外的 `dmb ish`。在那里，把 seq_cst 放松成 acquire/release 往往有可测收益。所以“哪种序更快”这个问题没有跨架构答案，只有“在你的目标机器上，用你的负载测”。

## fence：当交接点不止一个原子变量

有时你要一次发布一批数据，而“就绪”标志是数组或结构体的一部分，没有单一原子点可以承载 `release`。这时用 fence 把一段普通写和一次 `relaxed` 写隔开：

```cpp
#include <atomic>
#include <cstdio>
#include <thread>

int g_batch[8];
std::atomic<bool> g_ready{false};

void produce() {
    for (int i = 0; i < 8; ++i) g_batch[i] = i * i;     // 普通写
    // release fence：此前所有写对其他核可见，才允许后面的 relaxed 写被看到。
    std::atomic_thread_fence(std::memory_order_release);
    g_ready.store(true, std::memory_order_relaxed);
}

void consume() {
    while (!g_ready.load(std::memory_order_relaxed)) {}
    // acquire fence：此后的读不能提到这里之前，于此才"接住"对方的 release fence。
    std::atomic_thread_fence(std::memory_order_acquire);
    int sum = 0;
    for (int v : g_batch) sum += v;
    std::printf("sum=%d\n", sum);
}
```

规则是 fence 必须**两端都有**：只在一侧加 fence，另一侧的 relaxed 操作不构成同步。真正的 `release` 存 + `acquire` 读配对更简单，fence 的价值在于一次 fence 可以服务多次 relaxed 操作（例如一次发布 64 个标志位），减少了逐条加序的成本。

::: warning seq_cst fence 不是“更保险的 release”
`atomic_thread_fence(seq_cst)` 与 `seq_cst` 原子操作一起用时才产生全序效果；单独用在 relaxed 操作旁边，它并不能让那些 relaxed 操作进入全序。混用前先想清楚你要的到底是“同步”还是“单一全局顺序”。
:::

## 两条容易漏的细则

**一、RMW 的“读”部分比你预期弱。** `fetch_add(1, memory_order_release)` 只有写这一半是 release，它的读不带 acquire 语义；要读也带序，必须写 `acq_rel`。同理，`compare_exchange_weak(..., memory_order_acq_rel, memory_order_acquire)` 的失败路径只有 acquire——失败的 CAS 没有写，所以谈不上释放。

**二、不同原子变量之间没有隐含的顺序。** 每个原子变量各有一条修改顺序，但两条顺序之间没有关系。所以“我先 `add` A 再 `add` B，别人一定先看到 A”并不成立。需要“两处更新一起被看到”时，要么把它们合并成一个原子变量，要么用 release/acquire 建立跨变量顺序。

合法的序组合也有边界：成功序可以是任何有效的序（实践中别用 `consume`），失败序只能是 `relaxed` 或 `acquire`。给失败序传 `release` 或 `acq_rel` 违反前置条件，属于未定义行为，不要指望实现替你纠正。

## 从 seq_cst 到放松的顺序

放松是一个可以按步骤执行的过程，而不是一次灵感：

1. 全部写 `seq_cst`，让并发测试和 TSan 先通过。
2. 找出热路径上的原子操作，逐个问：“它和谁配对，要传递什么数据？”
3. 只有不携带数据的操作才降到 `relaxed`；携带数据的写保留 `release`，读保留 `acquire`。
4. 用 `-S` 检查指令是否真的变了——在 x86 上大量“放松”根本不改变机器码，只是放弃保证。
5. 在目标架构上跑压力测试（ARM 机器或 CI 的 arm64 runner）；收益与风险都要有数据，而不是“感觉快了”。

## 决策树

```mermaid
flowchart TD
    S["这段跨线程访问需要传递数据吗"] -->|"否：只计数、只统计"| R["relaxed<br/>仍保证原子性与单变量修改顺序"]
    S -->|"是"| T["是单向交接还是读-改-写"]
    T -->|"只发布：写一次、别人读"| REL["release 写"]
    T -->|"只消费：读别人发布的值"| ACQ["acquire 读"]
    T -->|"RMW：CAS、exchange、fetch_*"| AR["acq_rel<br/>失败序用 acquire"]
    T -->|"一次发布一批，没有单一交接点"| FEN["release fence + relaxed 写<br/>对侧 acquire fence + relaxed 读"]
    REL --> Q["能形式化证明放松正确吗"]
    ACQ --> Q
    AR --> Q
    FEN --> Q
    Q -->|"不能"| SC["seq_cst：默认答案"]
    Q -->|"能，且测量显示有收益"| OK["保留放松，在注释里写下理由与配对点"]
    R --> OK
```

决策树的根节点不是“哪个序更快”，而是“这里到底要不要传递数据”。九成的误用来自把 `relaxed` 用在了需要交接数据的地方，而不是来自“该用 acquire 却用了 acq_rel”。

## 怎么测：先看指令，再看时间

**第一步，看编译器给你生成了什么。** 上面的 `-S` 输出比任何博客都可靠：

```bash
clang++ -std=c++23 -O2 -S -masm=intel your_file.cpp -o your_file.s
# 关键观察：有没有 xchg / lock / mfence / dmb
```

**第二步，测端到端时间。** 用一个固定的迭代次数，比较同一段逻辑在两种序下的耗时，注意绑核、预热、取中位数，并加上超时保护：

```cpp
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

std::atomic<long> g_slot{0};

template <std::memory_order Order>
long bench(int threads, int iters) {
    g_slot.store(0, std::memory_order_relaxed);
    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([iters] {
            for (int i = 0; i < iters; ++i) {
                g_slot.fetch_add(1, Order);
            }
        });
    }
    for (auto& th : pool) th.join();
    auto dt = std::chrono::steady_clock::now() - t0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(dt).count();
}

int main() {
    constexpr int kIters = 200000;
    long rlx = bench<std::memory_order_relaxed>(2, kIters);
    long sc  = bench<std::memory_order_seq_cst>(2, kIters);
    std::printf("relaxed=%ld ns  seq_cst=%ld ns  ratio=%.3f\n",
                rlx, sc, static_cast<double>(sc) / static_cast<double>(rlx));
}
```

在 x86 上你会看到 `ratio` 接近 1.0——这不是测错了，而是上表的直接推论：两者都编译成 `lock inc`。真正值得测的是**纯写**的 seq_cst 与 release（`xchg` 对 `mov`），以及在高争用下两种实现的可扩展性差异。测量结果要和目标架构绑定才有意义，跨架构的“快 N 倍”不要引用。

## 小结

1. 六种序里只有 `seq_cst` 给出全序；`acquire`/`release` 只建立配对同步；`relaxed` 只保证原子性与单变量顺序。
2. 序加在交接点上：被发布的数据本身不需要原子，也不需要带序。
3. 默认写 `seq_cst`，有测量再放松；放松时在注释里写下配对的是哪一条操作。
4. x86 上 acquire/release 常常免费，seq_cst 的差价集中在纯写；ARM 上放松更有意义。
5. `consume` 不要用；fence 只在“一次发布多个点”时比配对更有价值。

接下来把这些序用到具体的无锁结构上，会立刻遇到两个新问题：CAS 循环怎么写才不活锁，以及节点什么时候才能释放。见 [原子操作实战](./atomics-in-depth)。
