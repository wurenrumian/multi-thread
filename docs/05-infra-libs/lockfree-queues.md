---
title: 无锁队列
description: SPSC、MPSC、MPMC 的差别与内存序写法，moodycamel、rigtorp、Boost.Lockfree 的取舍，以及一个可编译的 SPSC 环形队列。
---

# 无锁队列

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 24 分钟</span>

队列该选哪个，取决于**生产者和消费者各有几个线程**，而不是取决于“无锁”这个词有多好听。SPSC（单生产者单消费者）值得你亲手写，因为它的正确性只有两条不变量；MPMC（多生产者多消费者）不要手写，因为难的不是入队出队，而是内存回收。这一页给你一个完整可编译的 SPSC 环形队列，逐行解释每处内存序的理由，再告诉你其余场景该拿哪个现成的轮子。

## 1. 先按线程数量分类

```mermaid
flowchart TB
  A["谁写？"] --> B["1 个线程"]
  A --> C["N 个线程"]
  B --> D["谁读？"]
  D --> E["1 个线程 → SPSC"]
  D --> F["N 个线程 → SPMC"]
  C --> G["谁读？"]
  G --> H["1 个线程 → MPSC"]
  G --> I["N 个线程 → MPMC"]
  E --> J["两个索引 + acquire/release<br/>可手写，wait-free"]
  H --> K["生产者之间要互斥或 CAS<br/>消费者可批量取走"]
  I --> L["每槽序号或节点回收<br/>直接用库"]
```

| 模式 | 生产者 | 消费者 | 典型实现 | 难点在哪 |
| --- | --- | --- | --- | --- |
| SPSC | 1 | 1 | 手写环形、`rigtorp::SPSCQueue`、`boost::lockfree::spsc_queue` | 几乎没有难点，只有内存序写错的风险 |
| MPSC | N | 1 | `moodycamel::ConcurrentQueue`、Vyukov 侵入式链表 | 生产者之间的串行化；消费者要能一次取走一批 |
| SPMC | 1 | N | 少见，通常退化成 MPMC | 消费者之间抢同一个头 |
| MPMC | N | N | `moodycamel::ConcurrentQueue`、`rigtorp::MPMCQueue`、`boost::lockfree::queue` | 节点生命周期、ABA、回收延迟 |

绝大多数“我想用无锁队列”的需求，最后都会落到 SPSC 或 MPSC。真正的 MPMC 只出现在通用线程池的任务队列里——那种场景请直接用 TBB 的 `concurrent_queue`（见 [04 章 TBB](/04-runtimes/tbb)）或 moodycamel，不要自己写。

## 2. SPSC：唯一值得自己写的那种

环形缓冲区的结构非常简单：两块索引，一块固定大小的存储。

```text
槽位:   [0]   [1]   [2]   [3]   [4]   [5]   [6]   [7]
         ▲                             ▲
       head_                          tail_
    （消费者独占写）                （生产者独占写）
         └──────── 可读区间 ───────────┘
                                            └── 可写区间（回绕到 0）──┘

不变量：head_ ≤ tail_ ≤ head_ + Capacity
```

关键设计是**每个索引只有一个写者**。因为 `tail_` 只有生产者写，生产者读它时用 `relaxed` 就够了——没有人能同时改它，不需要和谁同步。反过来，生产者读 `head_` 必须用 `acquire`：它要看到消费者“已经把这个槽位腾出来”这个事实，包括消费者在此之前对槽位内容做的销毁动作。

这条规则可以总结成一句话：**自己的索引用 `relaxed`，别人的索引用 `acquire`，发布自己的索引用 `release`。**

| 操作 | 内存序 | 理由 |
| --- | --- | --- |
| 生产者读 `tail_` | `relaxed` | 只有自己写，没有其他写者需要同步 |
| 生产者读 `head_` | `acquire` | 必须看到消费者腾空槽位前的销毁操作 |
| 生产者写 `tail_` | `release` | 让“槽位已填充”先于“索引已前进”可见 |
| 消费者读 `head_` | `relaxed` | 只有自己写 |
| 消费者读 `tail_` | `acquire` | 必须看到生产者写入槽位的内容 |
| 消费者写 `head_` | `release` | 让“槽位已销毁”先于“索引已回退”可见 |

这六行如果用 `seq_cst` 全部替代，功能上不会错，但在 x86 上会多出不必要的全屏障，在 ARM 上会多出 `dmb ish`。用错的代价不是“慢一点”，是数据竞争——`relaxed` 读别人的索引，编译器可以把槽位读取提到索引读取之前，读到未构造的内存。

### 完整实现

下面的代码是自包含的，`clang++ -std=c++23 -fsyntax-only` 可以直接过语法检查。

```cpp
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>
#include <utility>

// 单生产者 / 单消费者有界环形队列。
// 容量必须是 2 的幂：索引回绕用掩码完成，不需要取模。
template <class T, std::size_t Capacity>
class SpscRing {
  static_assert(Capacity >= 2, "容量至少为 2");
  static_assert((Capacity & (Capacity - 1)) == 0, "容量必须是 2 的幂");
  static_assert(alignof(T) <= 64, "存储区按 64 字节对齐，over-aligned 类型请自行调整");

 public:
  SpscRing() = default;
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  ~SpscRing() {
    // 析构时假定没有并发：把没被消费的元素销毁，避免泄漏。
    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    for (std::size_t i = head; i != tail; ++i) {
      std::destroy_at(slot(i));
    }
  }

  // 只有生产者线程可以调用。构造抛异常时 tail_ 不前进，队列状态不变。
  template <class... Args>
  bool try_emplace(Args&&... args) {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    const std::size_t head = head_.load(std::memory_order_acquire);
    if (tail - head == Capacity) {
      return false;  // 满
    }
    std::construct_at(slot(tail), std::forward<Args>(args)...);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  // 只有消费者线程可以调用。
  bool try_pop(T& out) {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    if (head == tail) {
      return false;  // 空
    }
    out = std::move(*slot(head));
    std::destroy_at(slot(head));
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  // 近似值，仅供监控使用；不能用于正确性判断。
  std::size_t size() const noexcept {
    const std::size_t tail = tail_.load(std::memory_order_acquire);
    const std::size_t head = head_.load(std::memory_order_acquire);
    return tail - head;
  }

  static constexpr std::size_t capacity() noexcept { return Capacity; }

 private:
  static constexpr std::size_t kMask = Capacity - 1;

  T* slot(std::size_t i) noexcept {
    return std::launder(reinterpret_cast<T*>(&storage_[(i & kMask) * sizeof(T)]));
  }

  // 两个索引各占一条缓存行：生产者写 tail_ 不会让消费者手里的 head_ 失效。
  alignas(64) std::atomic<std::size_t> head_{0};
  alignas(64) std::atomic<std::size_t> tail_{0};
  alignas(64) unsigned char storage_[Capacity * sizeof(T)];
};

int main() {
  constexpr std::size_t kCapacity = 1024;
  constexpr int kItems = 1'000'000;

  SpscRing<int, kCapacity> ring;
  std::atomic<std::uint64_t> sum{0};

  {
    std::jthread producer([&ring] {
      for (int i = 0; i < kItems; ++i) {
        while (!ring.try_emplace(i)) {
          std::this_thread::yield();  // 满：退让。低延迟场景改成本核空转，见下文。
        }
      }
    });

    std::jthread consumer([&ring, &sum] {
      int value = 0;
      int got = 0;
      while (got < kItems) {
        if (ring.try_pop(value)) {
          sum.fetch_add(static_cast<std::uint64_t>(value),
                        std::memory_order_relaxed);
          ++got;
        }
      }
    });
  }  // 两个 jthread 在这里 join

  const std::uint64_t expected =
      static_cast<std::uint64_t>(kItems) * (kItems - 1) / 2;
  std::printf("sum = %llu, expected = %llu\n",
              static_cast<unsigned long long>(sum.load()),
              static_cast<unsigned long long>(expected));
}
```

几点值得单独说明：

- **索引单调递增，不取模**。超过 `Capacity` 之后靠无符号回绕，`tail - head` 的减法在模 $2^{64}$ 下依然正确，只要差值远小于 $2^{63}$。取模运算在热路径上是一个除法，能省就省。
- **`std::construct_at` / `std::destroy_at` 而不是赋值**。这才让队列支持非平凡类型（`std::string`、持有 `unique_ptr` 的结构），并且保证析构一定被调用。
- **`alignas(64)` 用在两个索引上**，不是审美：如果 `head_` 和 `tail_` 落在同一条缓存行，生产者每次推进 `tail_` 都会让消费者手里的整行失效——这就是 [伪共享](/03-memory-model/false-sharing)。把 64 换成 `std::hardware_destructive_interference_size` 在 GCC 上会触发 ABI 相关警告，跨编译器共享头文件时保守写 64 更省事。
- **满时的策略是要设计的**。上面用 `yield()` 只是为了让示例不空转；生产上的三种选择见下表。

| 满时的策略 | 行为 | 适合 | 代价 |
| --- | --- | --- | --- |
| 返回 `false`，调用方退让 | 不丢数据，不阻塞 | 通用 | 需要调用方处理，容易写成忙等 |
| 原地空转（`_mm_pause()`） | 延迟最低 | 已绑核、生产/消费速度接近 | 烧一个核；不在同一核上会拖慢对方 |
| 阻塞（信号量/条件变量） | 不烧 CPU | 生产速率远低于消费速率 | 唤醒延迟几十微秒起 |
| 覆盖最旧元素 | 永不阻塞 | 行情快照、遥测 | 丢数据，且需要消费者容忍 |

## 3. 批量接口：把原子操作摊薄

moodycamel 的 `ConcurrentQueue` 是 MPMC，单头文件、header-only。它真正的价值不在“无锁”，而在**批量接口**：一次处理几十个元素，把每个元素分摊到的原子操作降到接近零。

```cpp
// 可选依赖：moodycamel::ConcurrentQueue（单头文件 concurrentqueue.h），
// 未随仓库构建。API 以该头文件注释与项目 README 为准。
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "concurrentqueue.h"

int main() {
  constexpr int kItems = 1'000'000;
  moodycamel::ConcurrentQueue<int> queue;

  // token 绑定生产者身份：省掉每次入队时查线程 id 与挑选子队列的开销。
  moodycamel::ProducerToken token(queue);

  std::jthread producer([&queue, &token] {
    for (int i = 0; i < kItems; ++i) {
      // enqueue 返回 false 只表示这次没能分配/入队，重试同一个元素是安全的。
      while (!queue.enqueue(token, i)) {
        std::this_thread::yield();
      }
    }
  });

  std::vector<int> batch(256);
  std::size_t got = 0;
  std::uint64_t sum = 0;
  while (got < static_cast<std::size_t>(kItems)) {
    // 一次取走最多 batch.size() 个，返回实际取到的个数（可能是 0）。
    const std::size_t n = queue.try_dequeue_bulk(batch.begin(), batch.size());
    if (n == 0) {
      std::this_thread::yield();
      continue;
    }
    for (std::size_t i = 0; i < n; ++i) {
      sum += static_cast<std::uint64_t>(batch[i]);
    }
    got += n;
  }
  std::printf("got = %zu, sum = %llu\n", got,
              static_cast<unsigned long long>(sum));
}
```

使用这类库时有四条硬规矩：

1. **`size_approx()` 只是近似值**。它是给监控看的，用来做“队列是不是堵了”的判断可以，用来做“还能不能再塞 100 个”的判断会错。
2. **不要依赖它的内存序**。moodycamel 的同步点写得偏保守（交接处常见 `seq_cst`，只有单方拥有的字段才放宽），你把库当黑盒就行：入队之后的数据对出队方一定可见，别的不要假设。
3. **批量入队的失败语义要看头文件注释**。不同版本的 `enqueue_bulk` 在“部分成功”上的解释并不一致，盲目整批重试可能造成重复元素。批量**出队**没有这个问题：它返回实际取到的个数，语义清晰。
4. **`ProducerToken` 不是可选的性能优化，而是正确用法的一部分**。没有 token 时每次入队都要做一次线程身份判断，多线程下这部分开销会被放大。

## 4. rigtorp 与 Boost.Lockfree 的取舍

| 库 | 模式 | 容量 | 是否分配内存 | 关键机制 | 什么时候用 |
| --- | --- | --- | --- | --- | --- |
| `rigtorp::SPSCQueue` | SPSC | 构造时给，固定（内部多留一个松弛槽位区分满/空，容量不必是 2 的幂） | 构造时一次 | 索引各占一条缓存行，并**缓存对端索引**减少跨核读取 | 想要现成、又想要接近手写的性能 |
| `boost::lockfree::spsc_queue` | SPSC | `capacity<N>` 或构造参数 | 构造时一次 | wait-free 环形，`consume_all` 批量消费 | 已经在用 Boost |
| `boost::lockfree::queue` | MPMC | 固定（`capacity<N>` 预分配节点池）或动态 | 看配置 | 节点池 + 链表 | 元素较大、数量不多的 MPMC |
| `moodycamel::ConcurrentQueue` | MPMC | 动态 | 会 | 每线程子队列 + 批量 | 通用高吞吐 |
| `rigtorp::MPMCQueue` | MPMC | 构造时给，固定（容量不必是 2 的幂，内部按取模索引） | 构造时一次 | 每槽序号（turn）避免 ABA | 有界、低延迟、元素可平凡移动 |

`rigtorp/SPSCQueue` 比上面那个教学版多做了两件事，值得学：一是**不要求容量是 2 的幂**——索引用比较加回绕而不是掩码，代价是内部多留一个松弛槽位来区分满和空；二是**缓存对端索引**（记一个本地副本，只有当本地副本显示“可能满了/空了”时才去读真正的对端索引）。后一条把“每个元素一次跨核缓存行读取”降到“隔一段才读一次”，具体多久读一次取决于本地副本的判断，而不是固定频率。

Boost.Lockfree 有两个容易踩的点：

- **容量是硬的**。`spsc_queue` 到容量上限后 `push` 直接返回 `false`，没有“自动扩容”这回事。把 `capacity<1024>` 当成“起步容量”是常见误解。
- **`queue` 的节点从哪来**。有界配置在构造时预分配节点池，入队不需要再分配内存（满了返回 `false`）；无界配置走 `allocator`，一旦分配器阻塞，整个队列就不再保证无锁进展——你付出的是“无锁”的复杂度，却拿回了“可能等锁”的行为。另外，各平台的 `boost::atomic` 实现不同，官方文档建议运行时用 `is_lock_free()` 确认，而不是假设。

## 5. 伪共享与 ABA

### 伪共享

把 `head_` 和 `tail_` 放在同一个 `struct` 里、不加对齐，看起来省了几十字节，实际代价是每次入队都触发一次缓存行的跨核转移：

```text
未对齐（同一缓存行）:
  生产者核: 写 tail_  →  [ head_ | tail_ ] 失效  →  消费者核下次读 head_ 必须重新取行
  消费者核: 写 head_  →  [ head_ | tail_ ] 失效  →  生产者核下次读 head_ 必须重新取行
  结果：每次入队+出队至少两次行转移，单次几十纳秒，全在关键路径上

对齐后:
  [ head_ | padding ]      [ tail_ | padding ]
  生产者只碰第二行，消费者只碰第一行，交接频率由“每元素”降到“每缓存行”
```

检测手段：Linux 上用 `perf c2c record` + `perf c2c report` 看 HITM（modified 行被另一个核读走）次数；Windows 上用 VTune 的 Threading 分析看 “False Sharing”/ contended accesses；最土也最可靠的办法是**编译两个版本对比**——把 `alignas(64)` 改成 `alignas(1)`，同一个基准跑一遍。

::: warning 无锁不等于快
无锁队列在**低竞争**下赢锁，在**高竞争**下常常输。CAS 失败重试会把缓存行在所有核之间来回拉，竞争越激烈，每次重试越贵。四个线程往同一个 MPMC 队列里挤，吞吐往往低于“每线程一个队列 + 消费者轮询”。选队列之前先问：能不能让每个线程拥有自己的队列？
:::

### ABA

节点式的 MPMC 队列（链表）在出队时对 `head_` 做 CAS。考虑这个序列：

1. 线程 A 读到 `head_ == p`，准备 CAS。
2. 线程 B 把 `p` 弹出，`p` 归还到节点池。
3. 线程 C 从池里拿到 `p`，把它挂回队列。
4. 线程 A 的 CAS 成功——它以为 `head_` 还是原来的 `p`，实际上链表结构已经完全不同。

结果是丢元素或者同一个节点被两个线程同时持有。这就是 ABA。四种常见解法：

| 解法 | 做法 | 代价 |
| --- | --- | --- |
| 版本号/tagged pointer | 把指针和计数器打包进 16 字节，用双字 CAS | 需要 16 字节原子（`is_lock_free()` 要检查），x86 上是 `cmpxchg16b` |
| hazard pointer | 读之前先“声明我正在看这个节点”，回收方检查后延迟释放 | 每次读多一次写；实现复杂 |
| epoch / RCU 式回收 | 按代回收，等到所有线程都离开旧代 | 内存占用随线程数涨；回收有延迟 |
| 取消指针 | 有界数组 + 每槽序号（Vyukov 的 MPMC） | 需要固定容量；序号天然免疫 ABA |

这也是为什么 `rigtorp::MPMCQueue` 用“每槽一个序号”而不是“指针 CAS”：有界队列根本不需要回收指针，ABA 从设计上就不存在。如果你的元素大且数量不定，那就直接上 moodycamel，别自己在链表上打补丁。

## 6. 陷阱清单

- **把 SPSC 当 MPSC 用**。两个生产者同时调 `try_emplace`，`tail_` 上的读-改-写会丢更新，但队列不会立刻报错。TSan 只有在两个线程真的同时进入临界区时才报，测试跑得短就可能漏掉——所以这类错误必须在**类型**上防：文件里注释写清“仅单生产者”，或者让生产者句柄成为只有一处能拿到的对象。
- **用 `size()` 做背压**。它读的是两个索引的快照，中间两者都可能前进。用 `try_emplace` 的返回值做背压才是准的。
- **队列无界**。moodycamel 的队列不会满，生产者一旦快于消费者，内存就线性涨。无界队列把“背压问题”变成了“OOM 问题”，延迟指标还很好看。
- **元素析构在错误的线程**。谁 `try_pop` 谁负责销毁——如果元素持有 `thread_local` 资源或绑定了特定线程的分配器，跨线程销毁会踩坑（分配器那一页会说为什么）。
- **队列跨 NUMA 节点**。队列对象本身在哪块内存，决定了每次交接要不要走跨节点链路。队列放在消费者所在节点、生产者远程投递，是有意的设计；反过来通常是无意的。

## 7. 测量：怎么证明你的队列没白写

基准要有三件事：**固定元素总量、绑核、预热**。缺一个，数字就没有可比性。

一个能直接跑的骨架，省略了 `SpscRing` 的定义与 `<chrono>`、`<cstdio>` 的 include（同上），只保留与测量有关的部分。

```cpp
// 与上一节的 SpscRing 一起编译；这里省掉它的定义。
constexpr std::size_t kCapacity = 4096;
constexpr int kItems = 10'000'000;

SpscRing<std::uint64_t, kCapacity> ring;

auto run = [&](auto&& body) {
  const auto t0 = std::chrono::steady_clock::now();
  body();
  const auto t1 = std::chrono::steady_clock::now();
  const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
  std::printf("%.2f ns/item\n", ns / kItems);
};
```

四个必测的变体：

| 变体 | 改动 | 你要看的 |
| --- | --- | --- |
| 基线 | 两个索引分开缓存行 | ns/item 的起点 |
| 伪共享 | `alignas(64)` 改成 `alignas(8)` | 差距通常是数倍到十几倍，证明对齐有用 |
| 同核 | 生产者和消费者绑到同一颗核 | 队列本身的开销（没有缓存行转移） |
| 跨核 | 绑到同一 CCX/同一 socket 的两颗核 | 真实的交接成本 |

编译与运行：

```powershell
clang++ -std=c++23 -O2 -pthread ring.cpp -o ring.exe
.\ring.exe
```

输出形如 `sum = 499999500000, expected = 499999500000` 再加一行 `ns/item`。**不要相信第一次跑的数**：前几百万次里包含页错误、频率爬升、分支预测器冷启动。至少跑五轮，取后三轮的中位数；如果各轮之间相差超过 20%，说明绑核或频率控制没做好，先修环境再谈优化。

Linux 上还可以用 `perf c2c` 直接看缓存行争用，或者用 `perf stat -e cache-misses,cache-references` 对照两个版本。线程迁移的干扰用 `taskset -c 2,4` 排除。

## 8. 小结

- 分类先于选型：SPSC 手写，MPSC 用 moodycamel，MPMC 一律用库。
- SPSC 的内存序只有一条规则：自己的索引 `relaxed`，别人的索引 `acquire`，发布自己的索引 `release`。
- 缓存行对齐不是微优化，是两个索引在同一行时每次操作都要付的过路费。
- 批量接口是 MPMC 队列真正的性能来源，也是它语义最需要读文档的地方。
- 无锁在高竞争下可能输给锁；先问能不能让每个线程拥有自己的队列。

想继续深挖内存序的形式化部分，回 [03 章](/03-memory-model/memory-order)；想看这些队列怎么接到线程池上，09 章的线程池实战会用到它。
